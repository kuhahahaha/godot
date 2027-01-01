/**************************************************************************/
/*  rd_frame_replay.cpp                                                   */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Phase 3 — Offline Host Deterministic Replayer, Multi-Iteration         */
/* Zero-Drift Benchmark Workbench, Mobile TBDR Clamp Audit & --self-check */
/**************************************************************************/

#include "servers/rendering/rd_frame_replay.h"

#ifdef RD_ENABLED

#include "core/os/os.h"
#include "servers/rendering/rd_capture_cleanup.h"
#include "servers/rendering/rd_capture_format.h"
#include "servers/rendering/rd_frame_capture.h"
#include "servers/rendering/rd_frame_profiler.h"
#include "servers/rendering/rendering_device.h"

#ifdef METAL_ENABLED
#include "drivers/metal/rendering_context_driver_metal.h"
#include "drivers/metal/rendering_shader_container_metal.h"
#endif

#ifdef VULKAN_ENABLED
#include "drivers/vulkan/rendering_context_driver_vulkan.h"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#if defined(_WIN32)
#include <cstdlib>
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace rd_capture {

namespace {

#ifdef VULKAN_ENABLED
class HeadlessVulkanContext final : public RenderingContextDriverVulkan {
protected:
	const char *_get_platform_surface_extension() const override { return nullptr; }

public:
	SurfaceID surface_create(const void *) override { return 0; }
};
#endif

struct StandaloneRdSession {
	RenderingContextDriver *context = nullptr;
	RenderingDevice *rd = nullptr;

	bool init(std::string &r_err) {
#ifdef METAL_ENABLED
		context = memnew(RenderingContextDriverMetal);
#elif defined(VULKAN_ENABLED)
		context = memnew(HeadlessVulkanContext);
#else
		r_err = "No Metal or Vulkan RenderingContextDriver compiled in this build";
		return false;
#endif
		if (context->initialize() != OK) {
			memdelete(context);
			context = nullptr;
			r_err = "RenderingContextDriver::initialize() failed";
			return false;
		}
		rd = memnew(RenderingDevice);
		if (rd->initialize(context, DisplayServerEnums::INVALID_WINDOW_ID) != OK) {
			memdelete(rd);
			rd = nullptr;
			memdelete(context);
			context = nullptr;
			r_err = "RenderingDevice::initialize() failed";
			return false;
		}
		return true;
	}

	void shutdown() {
		if (rd) {
			rd->finalize();
			memdelete(rd);
			rd = nullptr;
		}
		if (context) {
			memdelete(context);
			context = nullptr;
		}
	}

	~StandaloneRdSession() {
		shutdown();
	}
};

static std::unordered_map<std::string, std::string> parse_kv_lines(const std::string &p_text) {
	std::unordered_map<std::string, std::string> kv;
	std::istringstream iss(p_text);
	std::string line;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		const size_t eq = line.find('=');
		if (eq != std::string::npos && eq > 0) {
			kv[line.substr(0, eq)] = line.substr(eq + 1);
		}
	}
	return kv;
}

static bool read_attachment_formats(ByteReader &r, Vector<RD::AttachmentFormat> &r_out) {
	uint32_t cnt = 0;
	if (!r.read_u32(cnt) || cnt > 256u || size_t(cnt) * 12u > r.remaining()) {
		return false;
	}
	r_out.resize(int(cnt));
	for (uint32_t i = 0; i < cnt; ++i) {
		uint32_t fmt = 0, smp = 0, usage = 0;
		if (!r.read_u32(fmt) || !r.read_u32(smp) || !r.read_u32(usage)) {
			return false;
		}
		RD::AttachmentFormat af;
		af.format = static_cast<RD::DataFormat>(fmt);
		af.samples = static_cast<RD::TextureSamples>(smp);
		af.usage_flags = usage;
		r_out.write[int(i)] = af;
	}
	return true;
}

static bool read_fb_passes(ByteReader &r, Vector<RD::FramebufferPass> &r_out) {
	uint32_t cnt = 0;
	if (!r.read_u32(cnt) || cnt > 64u) {
		return false;
	}
	r_out.resize(int(cnt));
	auto read_i32_vec = [&](Vector<int32_t> &v) -> bool {
		uint32_t n = 0;
		if (!r.read_u32(n) || n > 256u || size_t(n) * 4u > r.remaining()) {
			return false;
		}
		v.resize(int(n));
		for (uint32_t j = 0; j < n; ++j) {
			int32_t idx = 0;
			if (!r.read_i32(idx)) {
				return false;
			}
			v.write[int(j)] = idx;
		}
		return true;
	};
	for (uint32_t i = 0; i < cnt; ++i) {
		RD::FramebufferPass fp;
		if (!read_i32_vec(fp.color_attachments) ||
				!read_i32_vec(fp.input_attachments) ||
				!read_i32_vec(fp.resolve_attachments) ||
				!read_i32_vec(fp.preserve_attachments) ||
				!r.read_i32(fp.depth_attachment) ||
				!r.read_i32(fp.depth_resolve_attachment)) {
			return false;
		}
		r_out.write[int(i)] = fp;
	}
	return true;
}

static bool read_vertex_attrs(ByteReader &r, Vector<RD::VertexAttribute> &r_out, bool p_has_binding) {
	uint32_t cnt = 0;
	const size_t per_attr_bytes = p_has_binding ? 24u : 20u;
	if (!r.read_u32(cnt) || cnt > 256u || size_t(cnt) * per_attr_bytes > r.remaining()) {
		return false;
	}
	r_out.resize(int(cnt));
	for (uint32_t i = 0; i < cnt; ++i) {
		uint32_t loc = 0, off = 0, fmt = 0, stride = 0, freq = 0, binding = UINT32_MAX;
		if (!r.read_u32(loc) || !r.read_u32(off) || !r.read_u32(fmt) || !r.read_u32(stride) || !r.read_u32(freq)) {
			return false;
		}
		if (p_has_binding && !r.read_u32(binding)) {
			return false;
		}
		RD::VertexAttribute a;
		a.location = loc;
		a.offset = off;
		a.format = static_cast<RD::DataFormat>(fmt);
		a.stride = stride;
		a.frequency = static_cast<RD::VertexFrequency>(freq);
		if (p_has_binding) {
			a.binding = binding;
		}
		r_out.write[int(i)] = a;
	}
	return true;
}

static void infer_legacy_interleaved_bindings(Vector<RD::VertexAttribute> &r_attrs, uint32_t p_buf_count) {
	if (r_attrs.size() <= 1) {
		return;
	}
	if (p_buf_count == 1u) {
		for (int i = 0; i < r_attrs.size(); ++i) {
			r_attrs.write[i].binding = 0u;
		}
		return;
	}
	if (p_buf_count == 0u && r_attrs[0].stride > 0 && r_attrs[0].offset == 0) {
		bool all_same_stride_increasing = true;
		uint32_t prev_off = 0;
		for (int i = 1; i < r_attrs.size(); ++i) {
			if (r_attrs[i].stride != r_attrs[0].stride || r_attrs[i].offset <= prev_off || r_attrs[i].frequency != r_attrs[0].frequency) {
				all_same_stride_increasing = false;
				break;
			}
			prev_off = r_attrs[i].offset;
		}
		if (all_same_stride_increasing) {
			for (int i = 0; i < r_attrs.size(); ++i) {
				r_attrs.write[i].binding = 0u;
			}
		}
	}
}

static bool read_spec_consts(ByteReader &r, Vector<RD::PipelineSpecializationConstant> &r_out) {
	uint32_t cnt = 0;
	if (!r.read_u32(cnt) || cnt > 1024u || size_t(cnt) * 12u > r.remaining()) {
		return false;
	}
	r_out.resize(int(cnt));
	for (uint32_t i = 0; i < cnt; ++i) {
		uint32_t type = 0, cid = 0, raw = 0;
		if (!r.read_u32(type) || !r.read_u32(cid) || !r.read_u32(raw)) {
			return false;
		}
		RD::PipelineSpecializationConstant sc;
		sc.type = static_cast<RD::PipelineSpecializationConstantType>(type);
		sc.constant_id = cid;
		if (sc.type == RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL) {
			sc.bool_value = (raw != 0u);
		} else {
			sc.int_value = raw;
		}
		r_out.write[int(i)] = sc;
	}
	return true;
}

static bool read_stencil_op(ByteReader &r, RD::PipelineDepthStencilState::StencilOperationState &r_st) {
	uint32_t fail = 0, pass = 0, dfail = 0, cmp = 0;
	if (!r.read_u32(fail) || !r.read_u32(pass) || !r.read_u32(dfail) || !r.read_u32(cmp) ||
			!r.read_u32(r_st.compare_mask) || !r.read_u32(r_st.write_mask) || !r.read_u32(r_st.reference)) {
		return false;
	}
	r_st.fail = static_cast<RD::StencilOperation>(fail);
	r_st.pass = static_cast<RD::StencilOperation>(pass);
	r_st.depth_fail = static_cast<RD::StencilOperation>(dfail);
	r_st.compare = static_cast<RD::CompareOperator>(cmp);
	return true;
}

struct InitialResourceData {
	LogicalKind kind = KIND_NONE;
	uint64_t logical_id = 0;
	uint32_t layer = 0;
	uint64_t total_size = 0;
	std::vector<SparseRun> runs;
};

struct PdifRecord {
	uint32_t pdif_id = 0;
	uint64_t logical_id = 0;
	uint32_t offset_or_layer = 0;
	std::vector<uint8_t> bytes;
};

struct ClampAuditStats {
	uint32_t max_tex_dim = 0;
	uint32_t msaa_textures = 0;
	uint32_t oversized_textures_4k = 0;
	uint32_t max_push_constant_bytes = 0;
	uint32_t total_draw_passes = 0;
	uint32_t total_draws = 0;
	uint32_t total_dispatches = 0;
	uint32_t total_pipelines = 0;
	uint32_t total_shaders = 0;
};

static std::string format_clamp_audit(const std::string &p_profile, const ClampAuditStats &p_s) {
	std::string out;
	char buf[256];
	out += "=== CLAMP PROFILE AUDIT (" + p_profile + ") ===\n";
	std::snprintf(buf, sizeof(buf), "Shaders=%u Pipelines=%u DrawPasses=%u Draws=%u Dispatches=%u\n",
			p_s.total_shaders, p_s.total_pipelines, p_s.total_draw_passes, p_s.total_draws, p_s.total_dispatches);
	out += buf;
	std::snprintf(buf, sizeof(buf), "MaxTexDim=%upx (>4096 count=%u) MSAA_Textures=%u MaxPushConst=%uB\n",
			p_s.max_tex_dim, p_s.oversized_textures_4k, p_s.msaa_textures, p_s.max_push_constant_bytes);
	out += buf;

	bool clean = true;
	if (p_s.max_tex_dim > 4096u) {
		out += "  [WARN] Texture dimension exceeds mobile TBDR 4096px soft budget.\n";
		clean = false;
	}
	if (p_s.max_push_constant_bytes > 128u) {
		out += "  [WARN] Push constant exceeds 128B Vulkan mobile guaranteed minimum.\n";
		clean = false;
	}
	if (p_s.total_draw_passes > 16u) {
		out += "  [WARN] High RenderPass count (>16): check TBDR tile load/store merges.\n";
		clean = false;
	}
	if (clean) {
		out += "  [PASS] All mobile TBDR constraints satisfied.\n";
	}
	return out;
}

} // namespace

BenchStats compute_bench_stats(std::vector<double> p_samples) {
	BenchStats st{};
	if (p_samples.empty()) {
		return st;
	}
	std::sort(p_samples.begin(), p_samples.end());
	st.min_ms = p_samples.front();
	st.max_ms = p_samples.back();
	double sum = 0.0;
	for (double v : p_samples) {
		sum += v;
	}
	st.avg_ms = sum / double(p_samples.size());
	const size_t n = p_samples.size();
	st.p50_ms = p_samples[(n - 1u) / 2u];
	const size_t idx95 = std::min<size_t>(n - 1u, static_cast<size_t>(std::ceil(0.95 * double(n))) - 1u);
	st.p95_ms = p_samples[idx95];
	return st;
}

static float f16_bits_to_f32(uint16_t h) {
	const uint32_t sign = uint32_t(h & 0x8000u) << 16;
	const uint32_t exp = (h >> 10) & 0x1Fu;
	const uint32_t mant = h & 0x3FFu;
	uint32_t f = 0;
	if (exp == 0u) {
		if (mant == 0u) {
			f = sign;
		} else {
			uint32_t m = mant;
			int32_t e = -14;
			while ((m & 0x400u) == 0u) {
				m <<= 1;
				--e;
			}
			m &= 0x3FFu;
			f = sign | (uint32_t(e + 127) << 23) | (m << 13);
		}
	} else if (exp == 31u) {
		f = sign | 0x7F800000u | (mant << 13);
	} else {
		f = sign | ((exp + 112u) << 23) | (mant << 13);
	}
	float out = 0.0f;
	std::memcpy(&out, &f, sizeof(out));
	return out;
}

static uint8_t linear_hdr_to_srgb8(float v) {
	if (!(v > 0.0f)) {
		return 0u;
	}
	if (v >= 1.0f) {
		return 255u;
	}
	const float s = (v <= 0.0031308f) ? (v * 12.92f) : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
	const int iv = static_cast<int>(s * 255.0f + 0.5f);
	return static_cast<uint8_t>(std::clamp(iv, 0, 255));
}

static bool write_pixels_to_ppm(const std::string &p_path, uint32_t p_width, uint32_t p_height, uint32_t p_format, const uint8_t *p_pixels, size_t p_len) {
	if (p_path.empty() || p_width == 0 || p_height == 0 || !p_pixels) {
		return false;
	}
	const auto fmt = static_cast<RD::DataFormat>(p_format);
	const bool is_f16 = (fmt == RD::DATA_FORMAT_R16G16B16A16_SFLOAT);
	const bool is_f32 = (fmt == RD::DATA_FORMAT_R32G32B32A32_SFLOAT);
	const bool is_bgra = (fmt == RD::DATA_FORMAT_B8G8R8A8_UNORM || fmt == RD::DATA_FORMAT_B8G8R8A8_SRGB);
	const size_t bpp = is_f32 ? 16u : (is_f16 ? 8u : 4u);
	const size_t expected = size_t(p_width) * size_t(p_height) * bpp;
	if (p_len < expected) {
		return false;
	}
	std::FILE *fp = std::fopen(p_path.c_str(), "wb");
	if (!fp) {
		return false;
	}
	std::fprintf(fp, "P6\n%u %u\n255\n", p_width, p_height);
	std::vector<uint8_t> row(size_t(p_width) * 3u);
	for (uint32_t y = 0; y < p_height; ++y) {
		const uint8_t *src = p_pixels + size_t(y) * size_t(p_width) * bpp;
		for (uint32_t x = 0; x < p_width; ++x) {
			if (is_f16) {
				uint16_t h[4];
				std::memcpy(h, src + size_t(x) * 8u, 8);
				row[size_t(x) * 3u + 0u] = linear_hdr_to_srgb8(f16_bits_to_f32(h[0]));
				row[size_t(x) * 3u + 1u] = linear_hdr_to_srgb8(f16_bits_to_f32(h[1]));
				row[size_t(x) * 3u + 2u] = linear_hdr_to_srgb8(f16_bits_to_f32(h[2]));
			} else if (is_f32) {
				float f[4];
				std::memcpy(f, src + size_t(x) * 16u, 16);
				row[size_t(x) * 3u + 0u] = linear_hdr_to_srgb8(f[0]);
				row[size_t(x) * 3u + 1u] = linear_hdr_to_srgb8(f[1]);
				row[size_t(x) * 3u + 2u] = linear_hdr_to_srgb8(f[2]);
			} else if (is_bgra) {
				row[size_t(x) * 3u + 0u] = src[size_t(x) * 4u + 2u];
				row[size_t(x) * 3u + 1u] = src[size_t(x) * 4u + 1u];
				row[size_t(x) * 3u + 2u] = src[size_t(x) * 4u + 0u];
			} else {
				row[size_t(x) * 3u + 0u] = src[size_t(x) * 4u + 0u];
				row[size_t(x) * 3u + 1u] = src[size_t(x) * 4u + 1u];
				row[size_t(x) * 3u + 2u] = src[size_t(x) * 4u + 2u];
			}
		}
		if (std::fwrite(row.data(), 1, row.size(), fp) != row.size()) {
			std::fclose(fp);
			return false;
		}
	}
	std::fclose(fp);
	return true;
}

bool write_rgba8_to_ppm(const std::string &p_path, uint32_t p_width, uint32_t p_height, const uint8_t *p_rgba, size_t p_rgba_len) {
	return write_pixels_to_ppm(p_path, p_width, p_height, uint32_t(RD::DATA_FORMAT_R8G8B8A8_UNORM), p_rgba, p_rgba_len);
}

ReplayReport run_rd_replay(const ReplayOptions &p_opts) {
	ReplayReport report{};

	if (p_opts.input_path.empty()) {
		report.error = "input .rdcap path is empty";
		return report;
	}

	// Zero-GPU fast inspection path (--info)
	if (p_opts.info_only) {
		FileSummary sum = StreamReader::inspect_file(p_opts.input_path);
		if (!sum.valid) {
			report.error = sum.error;
			return report;
		}
		std::printf("================================================================\n");
		std::printf("RDCAP v%u INFO: %s (%.2f KiB)\n", sum.version, p_opts.input_path.c_str(), double(sum.file_size) / 1024.0);
		std::printf("Chunks=%u (SHDR=%u PIPE=%u RSRC=%u RSPC=%u USET=%u CMDS=%u PDIF=%u)\n",
				sum.chunk_count, sum.shader_chunks, sum.pipeline_chunks, sum.resource_chunks,
				sum.sparse_chunks, sum.uniform_set_chunks, sum.cmd_chunks, sum.pdif_chunks);
		const double ratio = sum.total_stored_bytes > 0 ? (double(sum.total_raw_bytes) / double(sum.total_stored_bytes)) : 1.0;
		std::printf("Payload: raw=%.2f KiB stored=%.2f KiB compression=%.2fx\n",
				double(sum.total_raw_bytes) / 1024.0, double(sum.total_stored_bytes) / 1024.0, ratio);
		std::printf("LAYT: %s [%s]\n", sum.layout_fingerprint.c_str(), sum.layout_matches ? "MATCH" : "MISMATCH");
		if (!sum.head_text.empty()) {
			std::printf("--- HEAD ---\n%s", sum.head_text.c_str());
		}
		if (!sum.present_meta.empty()) {
			std::printf("--- PRES ---\n%s", sum.present_meta.c_str());
		}
		if (!sum.prof_report.empty()) {
			std::printf("--- EMBEDDED FRAME F CAP_PROF ---\n%s", sum.prof_report.c_str());
		}
		std::printf("================================================================\n");
		report.ok = true;
		report.host_prof_report = sum.prof_report;
		return report;
	}

	// Open .rdcap & verify ABI layout fingerprint before touching GPU.
	StreamReader reader;
	FileSummary summary{};
	if (!reader.open(p_opts.input_path, summary)) {
		report.error = summary.error;
		return report;
	}
	const bool has_vattr_binding = (summary.layout_fingerprint.find("rsrc_abi=2") != std::string::npos);
	const bool layout_compat = summary.layout_matches ||
			(summary.layout_fingerprint == "rdcap_v1|fh=16|ch=32|page=4096|cmd_abi=2|rsrc_abi=1|pipe_abi=1|shdr_abi=2");
	if (!layout_compat) {
		report.error = "LAYT ABI fingerprint mismatch: file=" + summary.layout_fingerprint + " host=" + compute_layout_fingerprint();
		return report;
	}

	const auto pres_kv = parse_kv_lines(summary.present_meta);
	uint64_t expected_present_lid = 0;
	if (auto it = pres_kv.find("target_logical_id"); it != pres_kv.end() && !it->second.empty()) {
		expected_present_lid = std::strtoull(it->second.c_str(), nullptr, 10);
	}
	if (auto it = pres_kv.find("sha256"); it != pres_kv.end()) {
		report.expected_sha256 = it->second;
	}
	if (auto it = pres_kv.find("width"); it != pres_kv.end()) {
		report.present_width = static_cast<uint32_t>(std::strtoul(it->second.c_str(), nullptr, 10));
	}
	if (auto it = pres_kv.find("height"); it != pres_kv.end()) {
		report.present_height = static_cast<uint32_t>(std::strtoul(it->second.c_str(), nullptr, 10));
	}
	uint32_t present_fmt = uint32_t(RD::DATA_FORMAT_R8G8B8A8_UNORM);
	if (auto it = pres_kv.find("format"); it != pres_kv.end()) {
		present_fmt = static_cast<uint32_t>(std::strtoul(it->second.c_str(), nullptr, 10));
	}

	// Spin up standalone headless production RenderingDevice.
	StandaloneRdSession session;
	if (!session.init(report.error)) {
		return report;
	}
	RenderingDevice *rd = session.rd;
	// Ensure replayer does not itself record descriptors, and enable forced copy bits
	// via forced_usage_bits (P0-4: preserves FramebufferFormatKey equality!).
	rd->rd_capture_set_enabled(false);
	rd->rd_capture_set_replay_copy_override(true);

	std::unordered_map<uint64_t, RID> logical_to_rid;
	std::vector<RID> created_rids_in_order;
	struct CreatedRidsCleanup {
		RenderingDevice *rd;
		std::vector<RID> &rids;
		~CreatedRidsCleanup() {
			if (!rd) {
				return;
			}
			for (auto it = rids.rbegin(); it != rids.rend(); ++it) {
				if (it->is_valid()) {
					rd->free_rid(*it);
				}
			}
		}
	} rids_cleanup{ rd, created_rids_in_order };
	auto lookup_rid = [&](uint64_t p_lid) -> RID {
		auto it = logical_to_rid.find(p_lid);
		return it != logical_to_rid.end() ? it->second : RID();
	};
	auto track_rid = [&](uint64_t p_lid, RID p_rid) {
		logical_to_rid[p_lid] = p_rid;
		created_rids_in_order.push_back(p_rid);
	};
	std::unordered_map<uint64_t, uint32_t> buffer_sizes;
	std::unordered_map<uint64_t, uint32_t> buffer_creation_bits;
	std::unordered_map<uint64_t, uint8_t *> active_dynamic_maps;
	std::unordered_map<uint64_t, RD::TextureFormat> texture_formats;
	std::vector<InitialResourceData> initial_data_list;
	std::unordered_map<uint32_t, PdifRecord> pdif_map;

	// Pre-scan RSRC texture chunks to infer any dynamically added shareable formats
	// (e.g. from RenderingDevice::_texture_ensure_shareable_format) on owner textures.
	std::unordered_map<uint64_t, std::vector<uint32_t>> inferred_shareable_formats;
	for (const auto &entry : summary.chunks) {
		if (entry.header.tag != Tag::RSRC) {
			continue;
		}
		std::vector<uint8_t> payload;
		if (!reader.read_chunk_payload(entry, payload) || payload.empty()) {
			continue;
		}
		ByteReader br(payload.data(), payload.size());
		uint8_t kind_u8 = 0;
		uint64_t lid = 0;
		if (!br.read_u8(kind_u8) || !br.read_u64(lid) || static_cast<LogicalKind>(kind_u8) != KIND_TEXTURE) {
			continue;
		}
		uint8_t ckind_u8 = 0, is_res = 0, is_disc = 0;
		uint32_t fmt = 0, w = 0, h = 0, d = 1, layers = 1, mips = 1, ttype = 0, smp = 0, usage = 0, sf_cnt = 0;
		if (!br.read_u8(ckind_u8) || !br.read_u32(fmt) || !br.read_u32(w) || !br.read_u32(h) ||
				!br.read_u32(d) || !br.read_u32(layers) || !br.read_u32(mips) || !br.read_u32(ttype) ||
				!br.read_u32(smp) || !br.read_u32(usage) || !br.read_u32(sf_cnt) || sf_cnt > 64u) {
			continue;
		}
		for (uint32_t s = 0; s < sf_cnt; ++s) {
			uint32_t dummy = 0;
			if (!br.read_u32(dummy)) {
				break;
			}
		}
		uint32_t vfmt = 0, sr = 0, sg = 0, sb = 0, sa = 0;
		uint64_t owner_lid = 0;
		if (!br.read_u8(is_res) || !br.read_u8(is_disc) || !br.read_u32(vfmt) || !br.read_u32(sr) ||
				!br.read_u32(sg) || !br.read_u32(sb) || !br.read_u32(sa) || !br.read_u64(owner_lid)) {
			continue;
		}
		if (owner_lid != 0 && vfmt != uint32_t(RD::DATA_FORMAT_MAX) && vfmt != fmt) {
			auto &vec = inferred_shareable_formats[owner_lid];
			if (std::find(vec.begin(), vec.end(), vfmt) == vec.end()) {
				vec.push_back(vfmt);
			}
		}
	}
	std::vector<std::vector<uint8_t>> cmd_blobs;
	ClampAuditStats clamp_stats{};

	// Pass 1: Reconstruct all resources & collect RSPC initial runs, PDIF deltas, and CMDS blobs.
	for (const ChunkIndexEntry &entry : summary.chunks) {
		std::vector<uint8_t> payload;
		if (!reader.read_chunk_payload(entry, payload)) {
			report.error = "Failed to decode chunk payload";
			return report;
		}
		ByteReader br(payload.data(), payload.size());

		if (entry.header.tag == Tag::SHDR) {
			uint64_t lid = 0, bc_len = 0;
			std::string name;
			if (!br.read_u64(lid) || !br.read_string(name) || !br.read_u64(bc_len) || bc_len > br.remaining()) {
				report.error = "Corrupt SHDR chunk";
				return report;
			}
			Vector<uint8_t> bc;
			bc.resize(int(bc_len));
			if (bc_len > 0) {
				br.read_bytes(bc.ptrw(), size_t(bc_len));
			}
#ifdef METAL_ENABLED
			if (rd->get_device_api_name() == "Metal" && !bc.is_empty() &&
					rd->rd_capture_get_coordinator() && rd->rd_capture_get_coordinator()->get_driver()) {
				Ref<RenderingShaderContainer> sc = rd->rd_capture_get_coordinator()->get_driver()->get_shader_container_format().create_container();
				Ref<RenderingShaderContainerMetal> rscm = sc;
				if (rscm.is_valid() && rscm->from_bytes(bc) && rscm->retarget_for_replay_host()) {
					bc = rscm->to_bytes();
				}
			}
#endif
			uint32_t imm_cnt = 0;
			Vector<RD::PipelineImmutableSampler> imm_samplers;
			if (br.remaining() >= 4u) {
				if (!br.read_u32(imm_cnt) || imm_cnt > 64u) {
					report.error = "Corrupt SHDR immutable samplers count";
					return report;
				}
				for (uint32_t im = 0; im < imm_cnt; ++im) {
					uint32_t utype = 0, bind = 0, scnt = 0;
					if (!br.read_u32(utype) || !br.read_u32(bind) || !br.read_u32(scnt) || scnt > 64u || size_t(scnt) * 8u > br.remaining()) {
						report.error = "Corrupt SHDR immutable sampler entry";
						return report;
					}
					RD::PipelineImmutableSampler pis;
					pis.uniform_type = static_cast<RD::UniformType>(utype);
					pis.binding = bind;
					for (uint32_t s = 0; s < scnt; ++s) {
						uint64_t slid = 0;
						if (!br.read_u64(slid)) {
							report.error = "Corrupt SHDR immutable sampler lid";
							return report;
						}
						pis.append_id(lookup_rid(slid));
					}
					imm_samplers.push_back(pis);
				}
			}
			RID shd = imm_samplers.is_empty()
					? rd->shader_create_from_bytecode(bc)
					: rd->shader_create_from_bytecode_with_samplers(bc, RID(), imm_samplers);
			if (!shd.is_valid()) {
				report.error = "Failed to reconstruct shader: " + name;
				return report;
			}
			track_rid(lid, shd);
			clamp_stats.total_shaders++;
		} else if (entry.header.tag == Tag::RSRC) {
			uint8_t kind_u8 = 0;
			uint64_t lid = 0;
			if (!br.read_u8(kind_u8) || !br.read_u64(lid)) {
				report.error = "Corrupt RSRC header";
				return report;
			}
			const auto kind = static_cast<LogicalKind>(kind_u8);
			if (kind == KIND_BUFFER) {
				uint8_t bkind_u8 = 0, use_restart = 0;
				uint32_t sz = 0, uflags = 0, cbits = 0, icnt = 0, ifmt = 0, tbel = 0, tbfmt = 0;
				if (!br.read_u8(bkind_u8) || !br.read_u32(sz) || !br.read_u32(uflags) || !br.read_u32(cbits) ||
						!br.read_u32(icnt) || !br.read_u32(ifmt) || !br.read_u8(use_restart) ||
						!br.read_u32(tbel) || !br.read_u32(tbfmt)) {
					report.error = "Corrupt RSRC buffer";
					return report;
				}
				RID buf;
				const auto bk = static_cast<BufferKind>(bkind_u8);
				if (bk == BUF_VERTEX) {
					buf = rd->vertex_buffer_create(sz, {}, BitField<RD::BufferCreationBits>(cbits));
				} else if (bk == BUF_INDEX) {
					buf = rd->index_buffer_create(icnt, static_cast<RD::IndexBufferFormat>(ifmt), {}, use_restart != 0, BitField<RD::BufferCreationBits>(cbits));
				} else if (bk == BUF_UNIFORM) {
					buf = rd->uniform_buffer_create(sz, {}, BitField<RD::BufferCreationBits>(cbits));
				} else if (bk == BUF_TEXTURE) {
					buf = rd->texture_buffer_create(tbel, static_cast<RD::DataFormat>(tbfmt));
				} else {
					buf = rd->storage_buffer_create(sz, {}, BitField<RD::StorageBufferUsage>(uflags), BitField<RD::BufferCreationBits>(cbits));
				}
				if (!buf.is_valid()) {
					report.error = "Failed to create replayer buffer";
					return report;
				}
				track_rid(lid, buf);
				buffer_sizes[lid] = sz;
				buffer_creation_bits[lid] = cbits;
			} else if (kind == KIND_TEXTURE) {
				uint8_t ckind_u8 = 0, is_res = 0, is_disc = 0;
				uint32_t fmt = 0, w = 0, h = 0, d = 1, layers = 1, mips = 1, ttype = 0, smp = 0, usage = 0, sf_cnt = 0;
				if (!br.read_u8(ckind_u8) || !br.read_u32(fmt) || !br.read_u32(w) || !br.read_u32(h) ||
						!br.read_u32(d) || !br.read_u32(layers) || !br.read_u32(mips) || !br.read_u32(ttype) ||
						!br.read_u32(smp) || !br.read_u32(usage) || !br.read_u32(sf_cnt)) {
					report.error = "Corrupt RSRC texture";
					return report;
				}
				RD::TextureFormat tf;
				tf.format = static_cast<RD::DataFormat>(fmt);
				tf.width = w;
				tf.height = h;
				tf.depth = d;
				tf.array_layers = layers;
				tf.mipmaps = mips;
				tf.texture_type = static_cast<RD::TextureType>(ttype);
				tf.samples = static_cast<RD::TextureSamples>(smp);
				// P0-4: Preserve exact recorded usage_bits so FramebufferFormatKey matches pipelines;
				// rd_capture_set_replay_copy_override(true) injects driver copy bits via forced_usage_bits.
				tf.usage_bits = usage;
				if (sf_cnt > 64u || size_t(sf_cnt) * 4u > br.remaining()) {
					report.error = "Corrupt RSRC shareable_formats count";
					return report;
				}
				for (uint32_t s = 0; s < sf_cnt; ++s) {
					uint32_t sf = 0;
					if (!br.read_u32(sf)) {
						report.error = "Corrupt RSRC shareable_formats";
						return report;
					}
					tf.shareable_formats.push_back(static_cast<RD::DataFormat>(sf));
				}
				if (auto isf = inferred_shareable_formats.find(lid); isf != inferred_shareable_formats.end()) {
					if (!tf.shareable_formats.has(tf.format)) {
						tf.shareable_formats.push_back(tf.format);
					}
					for (uint32_t extra_fmt : isf->second) {
						const auto df = static_cast<RD::DataFormat>(extra_fmt);
						if (!tf.shareable_formats.has(df)) {
							tf.shareable_formats.push_back(df);
						}
					}
				}
				uint32_t vfmt = 0, sr = 0, sg = 0, sb = 0, sa = 0;
				uint64_t owner_lid = 0;
				uint32_t sl_layer = 0, sl_mip = 0, sl_mips = 1, sl_type = 0, sl_layers = 0;
				if (!br.read_u8(is_res) || !br.read_u8(is_disc) || !br.read_u32(vfmt) || !br.read_u32(sr) ||
						!br.read_u32(sg) || !br.read_u32(sb) || !br.read_u32(sa) || !br.read_u64(owner_lid) ||
						!br.read_u32(sl_layer) || !br.read_u32(sl_mip) || !br.read_u32(sl_mips) ||
						!br.read_u32(sl_type) || !br.read_u32(sl_layers)) {
					report.error = "Corrupt RSRC texture tail";
					return report;
				}
				tf.is_resolve_buffer = (is_res != 0);
				tf.is_discardable = (is_disc != 0);
				RD::TextureView tv;
				tv.format_override = static_cast<RD::DataFormat>(vfmt);
				tv.swizzle_r = static_cast<RD::TextureSwizzle>(sr);
				tv.swizzle_g = static_cast<RD::TextureSwizzle>(sg);
				tv.swizzle_b = static_cast<RD::TextureSwizzle>(sb);
				tv.swizzle_a = static_cast<RD::TextureSwizzle>(sa);

				const uint32_t max_dim = std::max({ w, h, d });
				clamp_stats.max_tex_dim = std::max(clamp_stats.max_tex_dim, max_dim);
				if (max_dim > 4096u) {
					clamp_stats.oversized_textures_4k++;
				}
				if (tf.samples != RD::TEXTURE_SAMPLES_1) {
					clamp_stats.msaa_textures++;
				}

				RID tex;
				const auto ck = static_cast<TextureCreateKind>(ckind_u8);
				if (ck == TEX_CREATE_SHARED && owner_lid != 0) {
					tex = rd->texture_create_shared(tv, lookup_rid(owner_lid));
				} else if (ck == TEX_CREATE_SHARED_SLICE && owner_lid != 0) {
					tex = rd->texture_create_shared_from_slice(tv, lookup_rid(owner_lid), sl_layer, sl_mip, sl_mips, static_cast<RD::TextureSliceType>(sl_type), sl_layers);
				} else {
					tex = rd->texture_create(tf, tv);
				}
				if (!tex.is_valid()) {
					report.error = "Failed to create replayer texture";
					return report;
				}
				track_rid(lid, tex);
				texture_formats[lid] = tf;
			} else if (kind == KIND_SAMPLER) {
				RD::SamplerState ss;
				uint32_t mag = 0, minf = 0, mipf = 0, ru = 0, rv = 0, rw = 0, cmp = 0, bc = 0;
				uint8_t aniso = 0, ecmp = 0, unnorm = 0;
				if (!br.read_u32(mag) || !br.read_u32(minf) || !br.read_u32(mipf) ||
						!br.read_u32(ru) || !br.read_u32(rv) || !br.read_u32(rw) ||
						!br.read_f32(ss.lod_bias) || !br.read_u8(aniso) || !br.read_f32(ss.anisotropy_max) ||
						!br.read_u8(ecmp) || !br.read_u32(cmp) || !br.read_f32(ss.min_lod) ||
						!br.read_f32(ss.max_lod) || !br.read_u32(bc) || !br.read_u8(unnorm)) {
					report.error = "Corrupt RSRC sampler";
					return report;
				}
				ss.mag_filter = static_cast<RD::SamplerFilter>(mag);
				ss.min_filter = static_cast<RD::SamplerFilter>(minf);
				ss.mip_filter = static_cast<RD::SamplerFilter>(mipf);
				ss.repeat_u = static_cast<RD::SamplerRepeatMode>(ru);
				ss.repeat_v = static_cast<RD::SamplerRepeatMode>(rv);
				ss.repeat_w = static_cast<RD::SamplerRepeatMode>(rw);
				ss.use_anisotropy = (aniso != 0);
				ss.enable_compare = (ecmp != 0);
				ss.compare_op = static_cast<RD::CompareOperator>(cmp);
				ss.border_color = static_cast<RD::SamplerBorderColor>(bc);
				ss.unnormalized_uvw = (unnorm != 0);
				RID smp = rd->sampler_create(ss);
				if (!smp.is_valid()) {
					report.error = "Failed to create replayer sampler";
					return report;
				}
				track_rid(lid, smp);
			} else if (kind == KIND_VERTEX_ARRAY) {
				uint32_t vcnt = 0, bcnt = 0, ocnt = 0;
				Vector<RD::VertexAttribute> attrs;
				if (!br.read_u32(vcnt) || !read_vertex_attrs(br, attrs, has_vattr_binding) || !br.read_u32(bcnt) || bcnt > 64u || size_t(bcnt) * 8u > br.remaining()) {
					report.error = "Corrupt RSRC vertex array";
					return report;
				}
				if (!has_vattr_binding) {
					infer_legacy_interleaved_bindings(attrs, bcnt);
				}
				Vector<RID> bufs;
				bufs.resize(int(bcnt));
				for (uint32_t b = 0; b < bcnt; ++b) {
					uint64_t blid = 0;
					if (!br.read_u64(blid)) {
						report.error = "Corrupt RSRC vertex array buffer";
						return report;
					}
					bufs.write[int(b)] = lookup_rid(blid);
				}
				if (!br.read_u32(ocnt) || ocnt > 64u || size_t(ocnt) * 8u > br.remaining()) {
					report.error = "Corrupt RSRC vertex array offsets";
					return report;
				}
				Vector<uint64_t> offs;
				offs.resize(int(ocnt));
				for (uint32_t o = 0; o < ocnt; ++o) {
					uint64_t off = 0;
					if (!br.read_u64(off)) {
						report.error = "Corrupt RSRC vertex array offset";
						return report;
					}
					offs.write[int(o)] = off;
				}
				RD::VertexFormatID vf = rd->vertex_format_create(attrs);
				RID va = rd->vertex_array_create(vcnt, vf, bufs, offs);
				if (!va.is_valid()) {
					report.error = "Failed to create replayer vertex array";
					return report;
				}
				track_rid(lid, va);
			} else if (kind == KIND_INDEX_ARRAY) {
				uint64_t ib_lid = 0;
				uint32_t ioff = 0, icnt = 0;
				if (!br.read_u64(ib_lid) || !br.read_u32(ioff) || !br.read_u32(icnt)) {
					report.error = "Corrupt RSRC index array";
					return report;
				}
				RID ia = rd->index_array_create(lookup_rid(ib_lid), ioff, icnt);
				if (!ia.is_valid()) {
					report.error = "Failed to create replayer index array";
					return report;
				}
				track_rid(lid, ia);
			} else if (kind == KIND_FRAMEBUFFER) {
				uint8_t is_empty = 0;
				int32_t ew = 0, eh = 0;
				uint32_t esmp = 0, vcnt = 1, tcnt = 0;
				if (!br.read_u8(is_empty) || !br.read_i32(ew) || !br.read_i32(eh) || !br.read_u32(esmp) || !br.read_u32(vcnt) || !br.read_u32(tcnt) || tcnt > 64u || size_t(tcnt) * 8u > br.remaining()) {
					report.error = "Corrupt RSRC framebuffer";
					return report;
				}
				Vector<RID> texs;
				texs.resize(int(tcnt));
				for (uint32_t t = 0; t < tcnt; ++t) {
					uint64_t tlid = 0;
					if (!br.read_u64(tlid)) {
						report.error = "Corrupt RSRC framebuffer tex";
						return report;
					}
					texs.write[int(t)] = tlid != 0 ? lookup_rid(tlid) : RID();
				}
				Vector<RD::AttachmentFormat> atts;
				Vector<RD::FramebufferPass> passes;
				if (!read_attachment_formats(br, atts) || !read_fb_passes(br, passes)) {
					report.error = "Corrupt RSRC framebuffer passes";
					return report;
				}
				RID fb;
				if (is_empty) {
					fb = rd->framebuffer_create_empty(Size2i(ew, eh), static_cast<RD::TextureSamples>(esmp));
				} else if (!passes.is_empty()) {
					fb = rd->framebuffer_create_multipass(texs, passes, RD::INVALID_ID, vcnt);
				} else {
					fb = rd->framebuffer_create(texs, RD::INVALID_ID, vcnt);
				}
				if (!fb.is_valid()) {
					report.error = "Failed to create replayer framebuffer";
					return report;
				}
				track_rid(lid, fb);
			}
		} else if (entry.header.tag == Tag::RSPC) {
			InitialResourceData init{};
			uint8_t kind_u8 = 0;
			if (!br.read_u8(kind_u8) || !br.read_u64(init.logical_id) || !br.read_u32(init.layer) || !br.read_u64(init.total_size)) {
				report.error = "Corrupt RSPC header";
				return report;
			}
			init.kind = static_cast<LogicalKind>(kind_u8);
			while (br.remaining() >= 16u) {
				uint64_t off = 0, len = 0;
				if (!br.read_u64(off) || !br.read_u64(len)) {
					report.error = "Corrupt RSPC run header";
					return report;
				}
				if (off == 0 && len == 0) {
					break;
				}
				if (len > br.remaining()) {
					report.error = "Truncated RSPC run bytes";
					return report;
				}
				SparseRun run{};
				run.offset = off;
				run.bytes.resize(size_t(len));
				br.read_bytes(run.bytes.data(), size_t(len));
				init.runs.push_back(std::move(run));
			}
			initial_data_list.push_back(std::move(init));
		} else if (entry.header.tag == Tag::USET) {
			uint64_t lid = 0, shd_lid = 0;
			uint32_t sset = 0, bcnt = 0;
			if (!br.read_u64(lid) || !br.read_u64(shd_lid) || !br.read_u32(sset) || !br.read_u32(bcnt)) {
				report.error = "Corrupt USET chunk";
				return report;
			}
			Vector<RD::Uniform> uniforms;
			uniforms.resize(int(bcnt));
			for (uint32_t b = 0; b < bcnt; ++b) {
				uint32_t utype = 0, bind = 0, icnt = 0;
				uint8_t imm = 0;
				if (!br.read_u32(utype) || !br.read_u32(bind) || !br.read_u8(imm) || !br.read_u32(icnt)) {
					report.error = "Corrupt USET binding";
					return report;
				}
				RD::Uniform u;
				u.uniform_type = static_cast<RD::UniformType>(utype);
				u.binding = bind;
				u.immutable_sampler = (imm != 0);
				for (uint32_t j = 0; j < icnt; ++j) {
					uint64_t mlid = 0;
					if (!br.read_u64(mlid)) {
						return report;
					}
					u.append_id(lookup_rid(mlid));
				}
				uniforms.write[int(b)] = u;
			}
			RID uset = rd->uniform_set_create(uniforms, lookup_rid(shd_lid), sset);
			if (!uset.is_valid()) {
				report.error = "Failed to create replayer uniform set";
				return report;
			}
			track_rid(lid, uset);
		} else if (entry.header.tag == Tag::PIPE) {
			uint8_t kind_u8 = 0;
			uint64_t lid = 0, shd_lid = 0;
			if (!br.read_u8(kind_u8) || !br.read_u64(lid) || !br.read_u64(shd_lid)) {
				report.error = "Corrupt PIPE header";
				return report;
			}
			const auto kind = static_cast<LogicalKind>(kind_u8);
			if (kind == KIND_COMPUTE_PIPELINE) {
				Vector<RD::PipelineSpecializationConstant> sc;
				if (!read_spec_consts(br, sc)) {
					report.error = "Corrupt compute PIPE spec consts";
					return report;
				}
				RID cp = rd->compute_pipeline_create(lookup_rid(shd_lid), sc);
				if (!cp.is_valid()) {
					report.error = "Failed to create replayer compute pipeline";
					return report;
				}
				track_rid(lid, cp);
				clamp_stats.total_pipelines++;
			} else if (kind == KIND_RENDER_PIPELINE) {
				uint32_t prim = 0, dyn = 0, fpass = 0, fb_vcnt = 1;
				Vector<RD::AttachmentFormat> fb_atts;
				Vector<RD::FramebufferPass> fb_passes;
				Vector<RD::VertexAttribute> vattrs;
				if (!br.read_u32(prim) || !br.read_u32(dyn) || !br.read_u32(fpass) ||
						!read_attachment_formats(br, fb_atts) || !read_fb_passes(br, fb_passes) ||
						!br.read_u32(fb_vcnt) || !read_vertex_attrs(br, vattrs, has_vattr_binding)) {
					report.error = "Corrupt render PIPE layout";
					return report;
				}
				if (!has_vattr_binding) {
					infer_legacy_interleaved_bindings(vattrs, 0u);
				}
				RD::PipelineRasterizationState rast;
				uint8_t b1 = 0, b2 = 0, b3 = 0, b4 = 0;
				uint32_t cull = 0, ff = 0;
				if (!br.read_u8(b1) || !br.read_u8(b2) || !br.read_u8(b3) || !br.read_u32(cull) ||
						!br.read_u32(ff) || !br.read_u8(b4) || !br.read_f32(rast.depth_bias_constant_factor) ||
						!br.read_f32(rast.depth_bias_clamp) || !br.read_f32(rast.depth_bias_slope_factor) ||
						!br.read_f32(rast.line_width) || !br.read_u32(rast.patch_control_points)) {
					report.error = "Corrupt render PIPE raster";
					return report;
				}
				rast.enable_depth_clamp = (b1 != 0);
				rast.discard_primitives = (b2 != 0);
				rast.wireframe = (b3 != 0);
				rast.cull_mode = static_cast<RD::PolygonCullMode>(cull);
				rast.front_face = static_cast<RD::PolygonFrontFace>(ff);
				rast.depth_bias_enabled = (b4 != 0);

				RD::PipelineMultisampleState msaa;
				uint32_t scnt = 0, sm_cnt = 0;
				uint8_t ss_en = 0, a2c = 0, a2o = 0;
				if (!br.read_u32(scnt) || !br.read_u8(ss_en) || !br.read_f32(msaa.min_sample_shading) ||
						!br.read_u8(a2c) || !br.read_u8(a2o) || !br.read_u32(sm_cnt)) {
					report.error = "Corrupt render PIPE msaa";
					return report;
				}
				msaa.sample_count = static_cast<RD::TextureSamples>(scnt);
				msaa.enable_sample_shading = (ss_en != 0);
				msaa.enable_alpha_to_coverage = (a2c != 0);
				msaa.enable_alpha_to_one = (a2o != 0);
				msaa.sample_mask.resize(int(sm_cnt));
				for (uint32_t m = 0; m < sm_cnt; ++m) {
					uint32_t mv = 0;
					if (!br.read_u32(mv)) {
						return report;
					}
					msaa.sample_mask.write[int(m)] = mv;
				}

				RD::PipelineDepthStencilState ds;
				uint8_t dt = 0, dw = 0, dr = 0, st = 0;
				uint32_t dcmp = 0;
				if (!br.read_u8(dt) || !br.read_u8(dw) || !br.read_u32(dcmp) || !br.read_u8(dr) ||
						!br.read_f32(ds.depth_range_min) || !br.read_f32(ds.depth_range_max) ||
						!br.read_u8(st) || !read_stencil_op(br, ds.front_op) || !read_stencil_op(br, ds.back_op)) {
					report.error = "Corrupt render PIPE depth/stencil";
					return report;
				}
				ds.enable_depth_test = (dt != 0);
				ds.enable_depth_write = (dw != 0);
				ds.depth_compare_operator = static_cast<RD::CompareOperator>(dcmp);
				ds.enable_depth_range = (dr != 0);
				ds.enable_stencil = (st != 0);

				RD::PipelineColorBlendState blend;
				uint8_t lop_en = 0;
				uint32_t lop = 0, ba_cnt = 0;
				if (!br.read_u8(lop_en) || !br.read_u32(lop) ||
						!br.read_f32(blend.blend_constant.r) || !br.read_f32(blend.blend_constant.g) ||
						!br.read_f32(blend.blend_constant.b) || !br.read_f32(blend.blend_constant.a) ||
						!br.read_u32(ba_cnt)) {
					report.error = "Corrupt render PIPE blend";
					return report;
				}
				blend.enable_logic_op = (lop_en != 0);
				blend.logic_op = static_cast<RD::LogicOperation>(lop);
				blend.attachments.resize(int(ba_cnt));
				for (uint32_t a = 0; a < ba_cnt; ++a) {
					RD::PipelineColorBlendState::Attachment ba;
					uint8_t eb = 0, wr = 1, wg = 1, wb = 1, wa = 1;
					uint32_t sc = 0, dc = 0, co = 0, sa = 0, da = 0, ao = 0;
					if (!br.read_u8(eb) || !br.read_u32(sc) || !br.read_u32(dc) || !br.read_u32(co) ||
							!br.read_u32(sa) || !br.read_u32(da) || !br.read_u32(ao) ||
							!br.read_u8(wr) || !br.read_u8(wg) || !br.read_u8(wb) || !br.read_u8(wa)) {
						return report;
					}
					ba.enable_blend = (eb != 0);
					ba.src_color_blend_factor = static_cast<RD::BlendFactor>(sc);
					ba.dst_color_blend_factor = static_cast<RD::BlendFactor>(dc);
					ba.color_blend_op = static_cast<RD::BlendOperation>(co);
					ba.src_alpha_blend_factor = static_cast<RD::BlendFactor>(sa);
					ba.dst_alpha_blend_factor = static_cast<RD::BlendFactor>(da);
					ba.alpha_blend_op = static_cast<RD::BlendOperation>(ao);
					ba.write_r = (wr != 0);
					ba.write_g = (wg != 0);
					ba.write_b = (wb != 0);
					ba.write_a = (wa != 0);
					blend.attachments.write[int(a)] = ba;
				}

				Vector<RD::PipelineSpecializationConstant> sc;
				if (!read_spec_consts(br, sc)) {
					report.error = "Corrupt render PIPE spec consts";
					return report;
				}

				RD::FramebufferFormatID fb_fmt = RD::INVALID_ID;
				if (!fb_passes.is_empty()) {
					fb_fmt = rd->framebuffer_format_create_multipass(fb_atts, fb_passes, fb_vcnt);
				} else if (!fb_atts.is_empty()) {
					fb_fmt = rd->framebuffer_format_create(fb_atts, fb_vcnt);
				} else {
					fb_fmt = rd->framebuffer_format_create_empty(msaa.sample_count);
				}
				RD::VertexFormatID vfmt = vattrs.is_empty() ? RD::INVALID_ID : rd->vertex_format_create(vattrs);

				RID rp = rd->render_pipeline_create(lookup_rid(shd_lid), fb_fmt, vfmt,
						static_cast<RD::RenderPrimitive>(prim), rast, msaa, ds, blend,
						BitField<RD::PipelineDynamicStateFlags>(dyn), fpass, sc);
				if (!rp.is_valid()) {
					report.error = "Failed to create replayer render pipeline";
					return report;
				}
				track_rid(lid, rp);
				clamp_stats.total_pipelines++;
			}
		} else if (entry.header.tag == Tag::PDIF) {
			PdifRecord rec{};
			uint32_t sz = 0;
			if (!br.read_u32(rec.pdif_id) || !br.read_u64(rec.logical_id) || !br.read_u32(rec.offset_or_layer) || !br.read_u32(sz) || sz > br.remaining()) {
				report.error = "Corrupt PDIF chunk";
				return report;
			}
			rec.bytes.resize(size_t(sz));
			if (sz > 0) {
				br.read_bytes(rec.bytes.data(), size_t(sz));
			}
			pdif_map[rec.pdif_id] = std::move(rec);
		} else if (entry.header.tag == Tag::CMDS) {
			cmd_blobs.push_back(std::move(payload));
		}
	}

	// Zero-Drift Initial State Reset Helper: restores every buffer & texture to exact RSPC snapshot!
	auto restore_initial_state = [&]() -> bool {
		// Pass 1 (before submit/sync): restore non-dynamic buffers and textures via GPU transfers.
		for (const InitialResourceData &init : initial_data_list) {
			RID res_rid = lookup_rid(init.logical_id);
			if (!res_rid.is_valid()) {
				continue;
			}
			if (init.kind == KIND_BUFFER) {
				const uint32_t cbits = buffer_creation_bits[init.logical_id];
				if ((cbits & RD::BUFFER_CREATION_DYNAMIC_PERSISTENT_BIT) != 0u) {
					// Deferred to Pass 2 after submit/sync so it writes into the exact ring slot
					// and frames_drawn generation used by execute_cmds_once(), never overwritten by GPU clears.
					continue;
				}
				const uint32_t bsz = buffer_sizes[init.logical_id];
				if (bsz > 0) {
					// P1-13: buffer_clear requires 4-byte multiple size; fall back to zeroed upload otherwise.
					if ((bsz % 4u) == 0u) {
						rd->buffer_clear(res_rid, 0, bsz);
					} else {
						std::vector<uint8_t> zeros(bsz, 0u);
						rd->buffer_update(res_rid, 0, bsz, zeros.data());
					}
				}
				for (const SparseRun &run : init.runs) {
					if (!run.bytes.empty() && run.offset <= bsz && run.bytes.size() <= bsz - run.offset) {
						rd->buffer_update(res_rid, uint32_t(run.offset), uint32_t(run.bytes.size()), run.bytes.data());
					}
				}
			} else if (init.kind == KIND_TEXTURE) {
				// P1-9: Strict bounds + overflow-safe sparse reconstruction.
				constexpr uint64_t kMaxTexResetBytes = 512ull * 1024ull * 1024ull;
				if (init.total_size == 0 || init.total_size > kMaxTexResetBytes) {
					continue;
				}
				const size_t dense_sz = static_cast<size_t>(init.total_size);
				Vector<uint8_t> dense;
				dense.resize(int(dense_sz));
				if (!dense.is_empty()) {
					std::memset(dense.ptrw(), 0, dense_sz);
					for (const SparseRun &run : init.runs) {
						if (run.offset <= dense_sz && run.bytes.size() <= dense_sz - run.offset) {
							std::memcpy(dense.ptrw() + run.offset, run.bytes.data(), run.bytes.size());
						}
					}
					rd->texture_update(res_rid, init.layer, dense);
				}
			}
		}
		// Flush GPU reset uploads cleanly before the timed iteration begins!
		rd->submit();
		rd->sync();

		// Pass 2 (after submit/sync): map every DYNAMIC_PERSISTENT_BIT buffer ONCE on the exact
		// frames_drawn slot that execute_cmds_once() will bind, zero-initialize, apply RSPC runs,
		// and keep the mapped pointer for in-frame PDIF updates so ring slots never desync or fail
		// the Metal/Vulkan single-map-per-frame assertion.
		active_dynamic_maps.clear();
		for (const auto &kv : buffer_creation_bits) {
			if ((kv.second & RD::BUFFER_CREATION_DYNAMIC_PERSISTENT_BIT) == 0u) {
				continue;
			}
			RID res_rid = lookup_rid(kv.first);
			const uint32_t bsz = buffer_sizes[kv.first];
			if (!res_rid.is_valid() || bsz == 0u) {
				continue;
			}
			uint8_t *dst = rd->buffer_persistent_map_advance(res_rid);
			if (dst != nullptr) {
				std::memset(dst, 0, bsz);
				active_dynamic_maps[kv.first] = dst;
			}
		}
		for (const InitialResourceData &init : initial_data_list) {
			if (init.kind != KIND_BUFFER) {
				continue;
			}
			auto dit = active_dynamic_maps.find(init.logical_id);
			if (dit == active_dynamic_maps.end() || dit->second == nullptr) {
				continue;
			}
			const uint32_t bsz = buffer_sizes[init.logical_id];
			for (const SparseRun &run : init.runs) {
				if (!run.bytes.empty() && run.offset <= bsz && run.bytes.size() <= bsz - run.offset) {
					std::memcpy(dit->second + run.offset, run.bytes.data(), run.bytes.size());
				}
			}
		}
		for (const auto &kv : active_dynamic_maps) {
			RID res_rid = lookup_rid(kv.first);
			if (res_rid.is_valid()) {
				rd->buffer_flush(res_rid);
			}
		}
		return true;
	};

	// Execute one complete replayed frame of CMDS.
	auto execute_cmds_once = [&](bool p_collect_clamp_stats) -> bool {
		RD::ComputeListID cur_cl = RD::INVALID_ID;
		RD::DrawListID cur_dl = RD::INVALID_ID;
		for (const auto &blob : cmd_blobs) {
			ByteReader br(blob.data(), blob.size());
			while (br.remaining() > 0) {
				uint8_t op_u8 = 0;
				if (!br.read_u8(op_u8)) {
					return false;
				}
				const auto op = static_cast<CmdOpcode>(op_u8);
				switch (op) {
					case CMD_LABEL_BEGIN: {
						std::string name;
						if (!br.read_string(name)) {
							return false;
						}
						rd->draw_command_begin_label(Span<char>(const_cast<char *>(name.c_str()), name.size()), Color(1, 1, 1, 1));
					} break;
					case CMD_LABEL_END:
						rd->draw_command_end_label();
						break;
					case CMD_BUFFER_UPDATE: {
						uint32_t pdif_id = 0, off = 0, sz = 0;
						uint64_t lid = 0;
						if (!br.read_u32(pdif_id) || !br.read_u64(lid) || !br.read_u32(off) || !br.read_u32(sz)) {
							return false;
						}
						auto pit = pdif_map.find(pdif_id);
						if (pit != pdif_map.end() && !pit->second.bytes.empty()) {
							auto dit = active_dynamic_maps.find(lid);
							if (dit != active_dynamic_maps.end() && dit->second != nullptr) {
								const uint32_t bsz = buffer_sizes[lid];
								if (off <= bsz && pit->second.bytes.size() <= bsz - off) {
									std::memcpy(dit->second + off, pit->second.bytes.data(), pit->second.bytes.size());
									rd->buffer_flush(logical_to_rid[lid]);
								}
							} else {
								rd->buffer_update(logical_to_rid[lid], off, uint32_t(pit->second.bytes.size()), pit->second.bytes.data());
							}
						}
					} break;
					case CMD_BUFFER_COPY: {
						uint64_t src = 0, dst = 0;
						uint32_t soff = 0, doff = 0, sz = 0;
						if (!br.read_u64(src) || !br.read_u64(dst) || !br.read_u32(soff) || !br.read_u32(doff) || !br.read_u32(sz)) {
							return false;
						}
						rd->buffer_copy(logical_to_rid[src], logical_to_rid[dst], soff, doff, sz);
					} break;
					case CMD_BUFFER_CLEAR: {
						uint64_t lid = 0;
						uint32_t off = 0, sz = 0;
						if (!br.read_u64(lid) || !br.read_u32(off) || !br.read_u32(sz)) {
							return false;
						}
						auto dit = active_dynamic_maps.find(lid);
						if (dit != active_dynamic_maps.end() && dit->second != nullptr) {
							const uint32_t bsz = buffer_sizes[lid];
							if (off <= bsz && sz <= bsz - off) {
								std::memset(dit->second + off, 0, sz);
								rd->buffer_flush(logical_to_rid[lid]);
							}
						} else {
							rd->buffer_clear(logical_to_rid[lid], off, sz);
						}
					} break;
					case CMD_TEXTURE_UPDATE: {
						uint32_t pdif_id = 0, layer = 0;
						uint64_t lid = 0;
						if (!br.read_u32(pdif_id) || !br.read_u64(lid) || !br.read_u32(layer)) {
							return false;
						}
						auto pit = pdif_map.find(pdif_id);
						if (pit != pdif_map.end() && !pit->second.bytes.empty()) {
							Vector<uint8_t> vec;
							vec.resize(int(pit->second.bytes.size()));
							std::memcpy(vec.ptrw(), pit->second.bytes.data(), pit->second.bytes.size());
							rd->texture_update(logical_to_rid[lid], layer, vec);
						}
					} break;
					case CMD_TEXTURE_COPY: {
						uint64_t src = 0, dst = 0;
						float sx = 0, sy = 0, sz = 0, dx = 0, dy = 0, dz = 0, w = 0, h = 0, d = 0;
						uint32_t smip = 0, dmip = 0, slay = 0, dlay = 0;
						if (!br.read_u64(src) || !br.read_u64(dst) ||
								!br.read_f32(sx) || !br.read_f32(sy) || !br.read_f32(sz) ||
								!br.read_f32(dx) || !br.read_f32(dy) || !br.read_f32(dz) ||
								!br.read_f32(w) || !br.read_f32(h) || !br.read_f32(d) ||
								!br.read_u32(smip) || !br.read_u32(dmip) || !br.read_u32(slay) || !br.read_u32(dlay)) {
							return false;
						}
						rd->texture_copy(logical_to_rid[src], logical_to_rid[dst], Vector3(sx, sy, sz), Vector3(dx, dy, dz), Vector3(w, h, d), smip, dmip, slay, dlay);
					} break;
					case CMD_TEXTURE_CLEAR: {
						uint64_t lid = 0;
						float r = 0, g = 0, b = 0, a = 0;
						uint32_t bmip = 0, mips = 0, blay = 0, lays = 0;
						if (!br.read_u64(lid) || !br.read_f32(r) || !br.read_f32(g) || !br.read_f32(b) || !br.read_f32(a) ||
								!br.read_u32(bmip) || !br.read_u32(mips) || !br.read_u32(blay) || !br.read_u32(lays)) {
							return false;
						}
						rd->texture_clear(logical_to_rid[lid], Color(r, g, b, a), bmip, mips, blay, lays);
					} break;
					case CMD_TEXTURE_RESOLVE: {
						uint64_t src = 0, dst = 0;
						if (!br.read_u64(src) || !br.read_u64(dst)) {
							return false;
						}
						rd->texture_resolve_multisample(logical_to_rid[src], logical_to_rid[dst]);
					} break;
					case CMD_COMPUTE_BEGIN:
						cur_cl = rd->compute_list_begin();
						break;
					case CMD_COMPUTE_BIND_PIPELINE: {
						uint64_t lid = 0;
						if (!br.read_u64(lid)) {
							return false;
						}
						rd->compute_list_bind_compute_pipeline(cur_cl, logical_to_rid[lid]);
					} break;
					case CMD_COMPUTE_BIND_UNIFORM_SET: {
						uint64_t lid = 0;
						uint32_t idx = 0;
						if (!br.read_u64(lid) || !br.read_u32(idx)) {
							return false;
						}
						rd->compute_list_bind_uniform_set(cur_cl, logical_to_rid[lid], idx);
					} break;
					case CMD_COMPUTE_SET_PUSH_CONSTANT: {
						uint32_t sz = 0;
						if (!br.read_u32(sz) || sz > br.remaining()) {
							return false;
						}
						std::vector<uint8_t> pc(sz);
						if (sz > 0) {
							br.read_bytes(pc.data(), sz);
						}
						if (p_collect_clamp_stats) {
							clamp_stats.max_push_constant_bytes = std::max(clamp_stats.max_push_constant_bytes, sz);
						}
						rd->compute_list_set_push_constant(cur_cl, pc.data(), sz);
					} break;
					case CMD_COMPUTE_DISPATCH: {
						uint32_t x = 0, y = 0, z = 0;
						if (!br.read_u32(x) || !br.read_u32(y) || !br.read_u32(z)) {
							return false;
						}
						if (p_collect_clamp_stats) {
							clamp_stats.total_dispatches++;
						}
						rd->compute_list_dispatch(cur_cl, x, y, z);
					} break;
					case CMD_COMPUTE_DISPATCH_INDIRECT: {
						uint64_t lid = 0;
						uint32_t off = 0;
						if (!br.read_u64(lid) || !br.read_u32(off)) {
							return false;
						}
						if (p_collect_clamp_stats) {
							clamp_stats.total_dispatches++;
						}
						rd->compute_list_dispatch_indirect(cur_cl, logical_to_rid[lid], off);
					} break;
					case CMD_COMPUTE_BARRIER:
						rd->compute_list_add_barrier(cur_cl);
						break;
					case CMD_COMPUTE_END:
						rd->compute_list_end();
						cur_cl = RD::INVALID_ID;
						break;
					case CMD_DRAW_BEGIN: {
						uint64_t fb_lid = 0;
						uint32_t dflags = 0, cc_floats = 0, csten = 0;
						float cdepth = 1.0f, rx = 0, ry = 0, rw = 0, rh = 0;
						if (!br.read_u64(fb_lid) || !br.read_u32(dflags) || !br.read_u32(cc_floats) ||
								(cc_floats % 4u) != 0u || cc_floats > 256u || size_t(cc_floats) * 4u > br.remaining()) {
							return false;
						}
						Vector<Color> clear_colors;
						clear_colors.resize(int(cc_floats / 4u));
						for (uint32_t c = 0; c < cc_floats / 4u; ++c) {
							Color col;
							if (!br.read_f32(col.r) || !br.read_f32(col.g) || !br.read_f32(col.b) || !br.read_f32(col.a)) {
								return false;
							}
							clear_colors.write[int(c)] = col;
						}
						if (!br.read_f32(cdepth) || !br.read_u32(csten) || !br.read_f32(rx) || !br.read_f32(ry) || !br.read_f32(rw) || !br.read_f32(rh)) {
							return false;
						}
						if (p_collect_clamp_stats) {
							clamp_stats.total_draw_passes++;
						}
						cur_dl = rd->draw_list_begin(logical_to_rid[fb_lid], BitField<RD::DrawFlags>(dflags), clear_colors, cdepth, csten, Rect2(rx, ry, rw, rh));
					} break;
					case CMD_DRAW_BIND_PIPELINE: {
						uint64_t lid = 0;
						if (!br.read_u64(lid)) {
							return false;
						}
						rd->draw_list_bind_render_pipeline(cur_dl, logical_to_rid[lid]);
					} break;
					case CMD_DRAW_BIND_UNIFORM_SET: {
						uint64_t lid = 0;
						uint32_t idx = 0;
						if (!br.read_u64(lid) || !br.read_u32(idx)) {
							return false;
						}
						rd->draw_list_bind_uniform_set(cur_dl, logical_to_rid[lid], idx);
					} break;
					case CMD_DRAW_BIND_VERTEX_ARRAY: {
						uint64_t lid = 0;
						if (!br.read_u64(lid)) {
							return false;
						}
						rd->draw_list_bind_vertex_array(cur_dl, logical_to_rid[lid]);
					} break;
					case CMD_DRAW_BIND_VERTEX_BUFFERS_FORMAT: {
						uint32_t vcnt = 0, bcnt = 0, ocnt = 0;
						Vector<RD::VertexAttribute> attrs;
						if (!br.read_u32(vcnt) || !read_vertex_attrs(br, attrs, has_vattr_binding) || !br.read_u32(bcnt) || bcnt > 64u || size_t(bcnt) * 8u > br.remaining()) {
							return false;
						}
						if (!has_vattr_binding) {
							infer_legacy_interleaved_bindings(attrs, bcnt);
						}
						Vector<RID> bufs;
						bufs.resize(int(bcnt));
						for (uint32_t b = 0; b < bcnt; ++b) {
							uint64_t blid = 0;
							if (!br.read_u64(blid)) {
								return false;
							}
							bufs.write[int(b)] = blid != 0 ? lookup_rid(blid) : RID();
						}
						if (!br.read_u32(ocnt) || ocnt > 64u || size_t(ocnt) * 8u > br.remaining()) {
							return false;
						}
						Vector<uint64_t> offs;
						offs.resize(int(ocnt));
						for (uint32_t o = 0; o < ocnt; ++o) {
							uint64_t off = 0;
							if (!br.read_u64(off)) {
								return false;
							}
							offs.write[int(o)] = off;
						}
						RD::VertexFormatID vf = rd->vertex_format_create(attrs);
						rd->draw_list_bind_vertex_buffers_format(cur_dl, vf, vcnt, Span<RID>(bufs.ptr(), bufs.size()), Span<uint64_t>(offs.ptr(), offs.size()));
					} break;
					case CMD_DRAW_CLEAR_DEPTH_RECTS: {
						float depth_val = 1.0f;
						uint32_t rcnt = 0;
						if (!br.read_f32(depth_val) || !br.read_u32(rcnt) || rcnt > 256u || size_t(rcnt) * 16u > br.remaining()) {
							return false;
						}
						Vector<Rect2i> rects;
						rects.resize(int(rcnt));
						for (uint32_t r = 0; r < rcnt; ++r) {
							int32_t rx = 0, ry = 0, rw = 0, rh = 0;
							if (!br.read_i32(rx) || !br.read_i32(ry) || !br.read_i32(rw) || !br.read_i32(rh)) {
								return false;
							}
							rects.write[int(r)] = Rect2i(rx, ry, rw, rh);
						}
						rd->draw_list_clear_depth_rects(cur_dl, depth_val, VectorView<Rect2i>(rects.ptr(), rects.size()));
					} break;
					case CMD_DRAW_NEXT_PASS:
						cur_dl = rd->draw_list_switch_to_next_pass();
						break;
					case CMD_DRAW_BIND_INDEX_ARRAY: {
						uint64_t lid = 0;
						if (!br.read_u64(lid)) {
							return false;
						}
						rd->draw_list_bind_index_array(cur_dl, logical_to_rid[lid]);
					} break;
					case CMD_DRAW_SET_PUSH_CONSTANT: {
						uint32_t sz = 0;
						if (!br.read_u32(sz) || sz > br.remaining()) {
							return false;
						}
						std::vector<uint8_t> pc(sz);
						if (sz > 0) {
							br.read_bytes(pc.data(), sz);
						}
						if (p_collect_clamp_stats) {
							clamp_stats.max_push_constant_bytes = std::max(clamp_stats.max_push_constant_bytes, sz);
						}
						rd->draw_list_set_push_constant(cur_dl, pc.data(), sz);
					} break;
					case CMD_DRAW_SET_VIEWPORT: {
						float x = 0, y = 0, w = 0, h = 0;
						if (!br.read_f32(x) || !br.read_f32(y) || !br.read_f32(w) || !br.read_f32(h)) {
							return false;
						}
						rd->draw_list_set_viewport(cur_dl, Rect2(x, y, w, h));
					} break;
					case CMD_DRAW_SET_SCISSOR: {
						float x = 0, y = 0, w = 0, h = 0;
						if (!br.read_f32(x) || !br.read_f32(y) || !br.read_f32(w) || !br.read_f32(h)) {
							return false;
						}
						rd->draw_list_enable_scissor(cur_dl, Rect2(x, y, w, h));
					} break;
					case CMD_DRAW_SET_BLEND_CONSTANTS: {
						float r = 0, g = 0, b = 0, a = 0;
						if (!br.read_f32(r) || !br.read_f32(g) || !br.read_f32(b) || !br.read_f32(a)) {
							return false;
						}
						rd->draw_list_set_blend_constants(cur_dl, Color(r, g, b, a));
					} break;
					case CMD_DRAW_SET_LINE_WIDTH: {
						float w = 1.0f;
						if (!br.read_f32(w)) {
							return false;
						}
						rd->draw_list_set_line_width(cur_dl, w);
					} break;
					case CMD_DRAW_DRAW:
					case CMD_DRAW_DRAW_INDEXED: {
						uint32_t inst = 1, pverts = 0;
						if (!br.read_u32(inst) || !br.read_u32(pverts)) {
							return false;
						}
						if (p_collect_clamp_stats) {
							clamp_stats.total_draws++;
						}
						rd->draw_list_draw(cur_dl, op == CMD_DRAW_DRAW_INDEXED, inst, pverts);
					} break;
					case CMD_DRAW_DRAW_INDIRECT:
					case CMD_DRAW_DRAW_INDEXED_INDIRECT: {
						uint64_t lid = 0;
						uint32_t off = 0, dcnt = 0, stride = 0;
						if (!br.read_u64(lid) || !br.read_u32(off) || !br.read_u32(dcnt) || !br.read_u32(stride)) {
							return false;
						}
						if (p_collect_clamp_stats) {
							clamp_stats.total_draws += dcnt;
						}
						rd->draw_list_draw_indirect(cur_dl, op == CMD_DRAW_DRAW_INDEXED_INDIRECT, logical_to_rid[lid], off, dcnt, stride);
					} break;
					case CMD_DRAW_END:
						rd->draw_list_end();
						cur_dl = RD::INVALID_ID;
						break;
					default:
						return false;
				}
			}
		}
		return true;
	};

	// Warmup iterations (zero-drift reset before each!).
	for (uint32_t w = 0; w < p_opts.warmup_iters; ++w) {
		restore_initial_state();
		if (!execute_cmds_once(false)) {
			report.error = "Command stream decode failed during warmup";
			return report;
		}
		rd->submit();
		rd->sync();
	}

	// Timed benchmark iterations (zero-drift reset before each!).
	const uint32_t iters = std::max<uint32_t>(1u, p_opts.bench_iters);
	std::vector<double> cpu_submit_samples;
	std::vector<double> total_wall_samples;
	std::vector<double> gpu_total_samples;
	cpu_submit_samples.reserve(iters);
	total_wall_samples.reserve(iters);
	gpu_total_samples.reserve(iters);

	for (uint32_t it = 0; it < iters; ++it) {
		restore_initial_state();

		// Arm host hardware GPU profiler when --prof is requested (uses live frame CB!).
		const bool prof_armed = p_opts.profile_host && rd->rd_capture_begin_local_gpu_profile(uint64_t(it + 1u));

		const auto t0 = std::chrono::steady_clock::now();
		if (!execute_cmds_once(it == 0)) {
			report.error = "Command stream execution failed";
			return report;
		}
		rd->submit();
		const auto t_sub = std::chrono::steady_clock::now();
		rd->sync();
		const auto t_end = std::chrono::steady_clock::now();

		const double submit_ms = std::chrono::duration<double, std::milli>(t_sub - t0).count();
		const double wall_ms = std::chrono::duration<double, std::milli>(t_end - t0).count();
		cpu_submit_samples.push_back(submit_ms);
		total_wall_samples.push_back(wall_ms);

		if (prof_armed) {
			report.host_prof_report = rd->rd_capture_finish_local_gpu_profile();
			const size_t pos = report.host_prof_report.find("gpu_total=");
			if (pos != std::string::npos) {
				const double gms = std::strtod(report.host_prof_report.c_str() + pos + 10u, nullptr);
				gpu_total_samples.push_back(gms);
			}
		}
	}

	report.cpu_submit = compute_bench_stats(cpu_submit_samples);
	report.total_wall = compute_bench_stats(total_wall_samples);
	if (!gpu_total_samples.empty()) {
		report.gpu_total = compute_bench_stats(gpu_total_samples);
	}

	// Read back final present target pixels for SHA-256 verification and/or PPM dump!
	if (expected_present_lid != 0 && logical_to_rid.count(expected_present_lid)) {
		RID present_tex = logical_to_rid[expected_present_lid];
		Vector<uint8_t> pixels = rd->texture_get_data(present_tex, 0);
		if (!pixels.is_empty()) {
			report.replayed_sha256 = sha256_hex(pixels.ptr(), size_t(pixels.size()));
			report.sha256_matched = !report.expected_sha256.empty() && (report.replayed_sha256 == report.expected_sha256);
			if (!p_opts.dump_ppm_path.empty() && report.present_width > 0 && report.present_height > 0) {
				write_pixels_to_ppm(p_opts.dump_ppm_path, report.present_width, report.present_height, present_fmt, pixels.ptr(), size_t(pixels.size()));
			}
		}
	}

	if (!p_opts.clamp_profile.empty()) {
		report.clamp_audit_report = format_clamp_audit(p_opts.clamp_profile, clamp_stats);
	}

	if (p_opts.verify_sha256 && !report.sha256_matched) {
		report.ok = false;
		report.error = "SHA-256 MISMATCH: expected=" + report.expected_sha256 + " actual=" + report.replayed_sha256;
		return report;
	}

	report.ok = true;
	return report;
}

bool run_rd_replay_self_check(std::string *r_summary) {
	std::string log;
	auto append = [&](const std::string &s) {
		log += s + "\n";
		std::printf("[SELF-CHECK] %s\n", s.c_str());
	};

	std::string temp_root = "/tmp";
#if defined(_WIN32)
	if (const char *env_tmp = std::getenv("TEMP")) {
		temp_root = env_tmp;
	} else {
		temp_root = ".";
	}
#else
	if (OS::get_singleton() && !OS::get_singleton()->get_cache_path().is_empty()) {
		temp_root = OS::get_singleton()->get_cache_path().utf8().get_data();
	}
#endif
	const std::string work_dir = temp_root + "/rd_capture_self_check";
#if defined(_WIN32)
	_mkdir(work_dir.c_str());
#else
	::mkdir(work_dir.c_str(), 0755);
#endif
	// Start clean.
	rd_capture_cleanup::cleanup_capture_dir(work_dir);

	std::string cap_file_path;
	std::string recorded_sha256;
	std::string frame_f_report;

	// ---- STEP 1: Record synthetic Compute -> Graphics + Mid-Frame PDIF on real GPU ----
	{
		StandaloneRdSession rec_session;
		std::string init_err;
		if (!rec_session.init(init_err)) {
			append("FAIL: Recorder RD init failed: " + init_err);
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}
		RenderingDevice *rd = rec_session.rd;
		rd->rd_capture_set_enabled(true);
		append("Recorder RD initialized (" + std::string(rd->get_device_api_name().utf8().get_data()) + " / " + std::string(rd->get_device_name().utf8().get_data()) + ")");

		// 1a. Compile real Compute Shader (writes deterministic 16x16 palette into SSBO).
		const char *comp_glsl = R"(
#version 450
layout(local_size_x = 16, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0, std430) buffer OutBuf {
    vec4 colors[256];
} out_buf;
layout(push_constant, std430) uniform Push {
    float phase;
    float scale;
    float pad0;
    float pad1;
} pc;
void main() {
    uint idx = gl_GlobalInvocationID.x;
    if (idx < 256u) {
        float x = float(idx % 16u) / 15.0;
        float y = float(idx / 16u) / 15.0;
        out_buf.colors[idx] = vec4(x * pc.scale, y * pc.scale, fract(x + y + pc.phase), 1.0);
    }
}
)";
		String comp_err;
		Vector<uint8_t> comp_spirv = rd->shader_compile_spirv_from_source(RD::SHADER_STAGE_COMPUTE, String(comp_glsl), RD::SHADER_LANGUAGE_GLSL, &comp_err, false);
		if (comp_spirv.is_empty()) {
			append("FAIL: Compute shader SPIR-V compile failed: " + std::string(comp_err.utf8().get_data()));
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}
		Vector<RD::ShaderStageSPIRVData> comp_stages;
		RD::ShaderStageSPIRVData cs_stage;
		cs_stage.shader_stage = RD::SHADER_STAGE_COMPUTE;
		cs_stage.spirv = comp_spirv;
		comp_stages.push_back(cs_stage);
		Vector<uint8_t> comp_bin = rd->shader_compile_binary_from_spirv(comp_stages, "self_check_compute");
		RID comp_shader = rd->shader_create_from_bytecode(comp_bin);
		RID comp_pipe = rd->compute_pipeline_create(comp_shader);

		// 1b. Compile real Vertex + Fragment shaders (fullscreen triangle sampling seeded texture + compute SSBO + mid-frame PDIF UBO).
		const char *vert_glsl = R"(
#version 450
layout(location = 0) out vec2 v_uv;
void main() {
    vec2 pos[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    gl_Position = vec4(pos[gl_VertexIndex], 0.0, 1.0);
    v_uv = pos[gl_VertexIndex] * 0.5 + 0.5;
}
)";
		const char *frag_glsl = R"(
#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 frag_color;
layout(set = 0, binding = 0, std430) readonly buffer InBuf {
    vec4 colors[256];
} in_buf;
layout(set = 0, binding = 1) uniform sampler2D u_tex;
layout(set = 0, binding = 2, std140) uniform TintUbo {
    vec4 tint;
} u_ubo;
void main() {
    uint cx = min(15u, uint(v_uv.x * 16.0));
    uint cy = min(15u, uint(v_uv.y * 16.0));
    vec4 c_ssbo = in_buf.colors[cy * 16u + cx];
    vec4 c_tex = texture(u_tex, v_uv);
    frag_color = vec4(clamp((c_ssbo.rgb * 0.5 + c_tex.rgb * 0.5) * u_ubo.tint.rgb, 0.0, 1.0), 1.0);
}
)";
		String vert_err, frag_err;
		Vector<uint8_t> vert_spirv = rd->shader_compile_spirv_from_source(RD::SHADER_STAGE_VERTEX, String(vert_glsl), RD::SHADER_LANGUAGE_GLSL, &vert_err, false);
		Vector<uint8_t> frag_spirv = rd->shader_compile_spirv_from_source(RD::SHADER_STAGE_FRAGMENT, String(frag_glsl), RD::SHADER_LANGUAGE_GLSL, &frag_err, false);
		if (vert_spirv.is_empty() || frag_spirv.is_empty()) {
			append("FAIL: Graphics shader compile failed");
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}
		Vector<RD::ShaderStageSPIRVData> gfx_stages;
		RD::ShaderStageSPIRVData vs_s, fs_s;
		vs_s.shader_stage = RD::SHADER_STAGE_VERTEX;
		vs_s.spirv = vert_spirv;
		fs_s.shader_stage = RD::SHADER_STAGE_FRAGMENT;
		fs_s.spirv = frag_spirv;
		gfx_stages.push_back(vs_s);
		gfx_stages.push_back(fs_s);
		Vector<uint8_t> gfx_bin = rd->shader_compile_binary_from_spirv(gfx_stages, "self_check_graphics");
		RID gfx_shader = rd->shader_create_from_bytecode(gfx_bin);

		// 1c. Create GPU resources: SSBO (4096 B), UBO (16 B), seeded 64x64 RGBA8 texture, sampler, 128x128 RGBA8 color target + framebuffer.
		RID ssbo = rd->storage_buffer_create(256u * 16u);
		const float init_tint[4] = { 0.25f, 0.25f, 0.25f, 1.0f };
		RID ubo = rd->uniform_buffer_create(16u, Span<uint8_t>(reinterpret_cast<const uint8_t *>(init_tint), 16u));

		Vector<uint8_t> tex_init;
		tex_init.resize(64 * 64 * 4);
		for (int y = 0; y < 64; ++y) {
			for (int x = 0; x < 64; ++x) {
				const int i = (y * 64 + x) * 4;
				const bool chk = (((x / 8) + (y / 8)) & 1) == 0;
				tex_init.write[i + 0] = chk ? 220 : 40;
				tex_init.write[i + 1] = uint8_t((x * 4) & 255);
				tex_init.write[i + 2] = uint8_t((y * 4) & 255);
				tex_init.write[i + 3] = 255;
			}
		}
		RD::TextureFormat src_tf;
		src_tf.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
		src_tf.width = 64;
		src_tf.height = 64;
		src_tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		Vector<Vector<uint8_t>> src_layers;
		src_layers.push_back(tex_init);
		RID src_tex = rd->texture_create(src_tf, RD::TextureView(), src_layers);

		RD::SamplerState ss;
		ss.mag_filter = RD::SAMPLER_FILTER_LINEAR;
		ss.min_filter = RD::SAMPLER_FILTER_LINEAR;
		RID sampler = rd->sampler_create(ss);

		RD::TextureFormat dst_tf;
		dst_tf.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
		dst_tf.width = 128;
		dst_tf.height = 128;
		dst_tf.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		RID dst_tex = rd->texture_create(dst_tf, RD::TextureView());

		Vector<RID> fb_texs;
		fb_texs.push_back(dst_tex);
		RID fb = rd->framebuffer_create(fb_texs);

		RD::PipelineColorBlendState blend;
		RD::PipelineColorBlendState::Attachment ba;
		blend.attachments.push_back(ba);
		RID gfx_pipe = rd->render_pipeline_create(gfx_shader, rd->framebuffer_get_format(fb), RD::INVALID_ID,
				RD::RENDER_PRIMITIVE_TRIANGLES, RD::PipelineRasterizationState(), RD::PipelineMultisampleState(),
				RD::PipelineDepthStencilState(), blend);

		Vector<RD::Uniform> comp_uniforms;
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 0;
			u.append_id(ssbo);
			comp_uniforms.push_back(u);
		}
		RID comp_uset = rd->uniform_set_create(comp_uniforms, comp_shader, 0);

		Vector<RD::Uniform> gfx_uniforms;
		{
			RD::Uniform u0;
			u0.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u0.binding = 0;
			u0.append_id(ssbo);
			gfx_uniforms.push_back(u0);
			RD::Uniform u1;
			u1.uniform_type = RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
			u1.binding = 1;
			u1.append_id(sampler);
			u1.append_id(src_tex);
			gfx_uniforms.push_back(u1);
			RD::Uniform u2;
			u2.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
			u2.binding = 2;
			u2.append_id(ubo);
			gfx_uniforms.push_back(u2);
		}
		RID gfx_uset = rd->uniform_set_create(gfx_uniforms, gfx_shader, 0);

		// Flush initial creations cleanly before Frame F.
		rd->submit();
		rd->sync();

		auto record_synthetic_frame = [&]() {
			// Mid-frame PDIF UBO update!
			const float mid_tint[4] = { 0.95f, 0.80f, 0.65f, 1.0f };
			rd->buffer_update(ubo, 0, 16u, mid_tint);

			const char lbl1[] = "SelfCheck_ComputeGen";
			rd->draw_command_begin_label(Span<char>(const_cast<char *>(lbl1), sizeof(lbl1) - 1), Color(0, 1, 0, 1));
			RD::ComputeListID cl = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(cl, comp_pipe);
			rd->compute_list_bind_uniform_set(cl, comp_uset, 0);
			const float pc[4] = { 0.37f, 1.0f, 0.0f, 0.0f };
			rd->compute_list_set_push_constant(cl, pc, sizeof(pc));
			rd->compute_list_dispatch(cl, 16, 1, 1);
			// Exercise mid-compute-list barrier recording & replay (must preserve pipeline/sets/PC!).
			rd->compute_list_add_barrier(cl);
			rd->compute_list_dispatch(cl, 16, 1, 1);
			rd->compute_list_end();
			rd->draw_command_end_label();

			const char lbl2[] = "SelfCheck_CompositeDraw";
			rd->draw_command_begin_label(Span<char>(const_cast<char *>(lbl2), sizeof(lbl2) - 1), Color(0, 0.5f, 1, 1));
			Vector<Color> clear_c;
			clear_c.push_back(Color(0.05f, 0.05f, 0.08f, 1.0f));
			RD::DrawListID dl = rd->draw_list_begin(fb, RD::DRAW_CLEAR_COLOR_0, clear_c);
			rd->draw_list_bind_render_pipeline(dl, gfx_pipe);
			rd->draw_list_bind_uniform_set(dl, gfx_uset, 0);
			rd->draw_list_draw(dl, false, 1, 3);
			rd->draw_list_end();
			rd->draw_command_end_label();
		};

		// ---- FRAME F: Zero-Perturbation Hardware GPU/CPU Profiling ----
		RdFrameCaptureCoordinator *coord = rd->rd_capture_get_coordinator();
		if (!rd->rd_capture_begin_local_gpu_profile(1u)) {
			append("FAIL: Could not arm Frame F local GPU profiler");
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}
		record_synthetic_frame();
		rd->submit(); // on_end_frame seals Frame F timestamps!
		rd->sync(); // fence finished -> safe GPU timestamp readback!

		frame_f_report = rd->rd_capture_finish_local_gpu_profile();
		if (frame_f_report.find("[HW_PROFILE_HEADER]") == std::string::npos) {
			append("FAIL: Frame F CAP_PROF report missing!");
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}
		append("PASS: Frame F hardware GPU/CPU profiler generated CAP_PROF (" + std::to_string(frame_f_report.size()) + " bytes)");

		// ---- FRAME F+1: Self-Contained Streaming .rdcap Capture ----
		SnapshotRequest f1_req{};
		f1_req.output_dir = work_dir;
		f1_req.label = "self_check";
		f1_req.profile_only = false;
		f1_req.present_texture_rid = dst_tex.get_id();
		if (!coord->start_frame_f1_capture_now(f1_req, frame_f_report)) {
			append("FAIL: start_frame_f1_capture_now failed");
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}
		record_synthetic_frame();
		rd->submit();
		rd->sync(); // Automatically reads back present target, commits .rdcap, and returns to IDLE!

		CaptureStatus st_f1 = rd->rd_capture_get_status();
		cap_file_path = st_f1.last_output_path;
		recorded_sha256 = st_f1.last_present_sha256;
		if (cap_file_path.empty() || recorded_sha256.empty()) {
			append("FAIL: Frame F+1 automatic commit did not produce .rdcap / SHA-256 (err=" + st_f1.last_error + ")");
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}
		append("PASS: Frame F+1 streamed self-contained .rdcap: " + cap_file_path + " (SHA256=" + recorded_sha256.substr(0, 16) + "...)");

		// Cleanly free synthetic recorder resources (zero RID leaks!).
		rd->free_rid(gfx_uset);
		rd->free_rid(comp_uset);
		rd->free_rid(gfx_pipe);
		rd->free_rid(fb);
		rd->free_rid(dst_tex);
		rd->free_rid(sampler);
		rd->free_rid(src_tex);
		rd->free_rid(ubo);
		rd->free_rid(ssbo);
		rd->free_rid(gfx_shader);
		rd->free_rid(comp_pipe);
		rd->free_rid(comp_shader);
	}
	// Recorder RenderingDevice is now 100% DESTROYED — proving offline replay uses zero live state!

	// ---- STEP 2: Zero-GPU --info Inspection ----
	{
		FileSummary info = StreamReader::inspect_file(cap_file_path);
		if (!info.valid || !info.layout_matches || info.shader_chunks < 2u || info.cmd_chunks < 1u || info.pdif_chunks < 1u || info.prof_report.empty()) {
			append("FAIL: --info verification failed (valid=" + std::to_string(info.valid) +
					" layt=" + std::to_string(info.layout_matches) +
					" shdr=" + std::to_string(info.shader_chunks) +
					" pdif=" + std::to_string(info.pdif_chunks) + ")");
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}
		append("PASS: Zero-GPU --info verified (chunks=" + std::to_string(info.chunk_count) +
				" shdr=" + std::to_string(info.shader_chunks) +
				" pipe=" + std::to_string(info.pipeline_chunks) +
				" rspc=" + std::to_string(info.sparse_chunks) +
				" pdif=" + std::to_string(info.pdif_chunks) + ")");
	}

	// ---- STEP 3: Offline Host Deterministic Replay + Zero-Drift Multi-Iter Bench + Bit-Exact SHA-256 ----
	{
		// First verify single-iteration replay (iter 1) produces exact recorded SHA-256.
		ReplayOptions single_opts{};
		single_opts.input_path = cap_file_path;
		single_opts.warmup_iters = 0u;
		single_opts.bench_iters = 1u;
		single_opts.verify_sha256 = true;
		ReplayReport single_rep = run_rd_replay(single_opts);
		if (!single_rep.ok || !single_rep.sha256_matched || single_rep.replayed_sha256 != recorded_sha256) {
			append("FAIL: Single-iter offline replay failed: " + single_rep.error);
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}

		// Now verify multi-iteration replay (warm=2 + bench=5) has ZERO inter-frame drift!
		ReplayOptions opts{};
		opts.input_path = cap_file_path;
		opts.warmup_iters = 2u;
		opts.bench_iters = 5u;
		opts.profile_host = true;
		opts.verify_sha256 = true;
		opts.clamp_profile = "mobile_tbdr";
		opts.dump_ppm_path = work_dir + "/rd_replay_self_check.ppm";

		ReplayReport rep = run_rd_replay(opts);
		if (!rep.ok || !rep.sha256_matched || rep.replayed_sha256 != single_rep.replayed_sha256) {
			append("FAIL: Multi-iter offline replay failed or drifted: " + rep.error);
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}
		char bench_buf[256];
		std::snprintf(bench_buf, sizeof(bench_buf),
				"PASS: Offline Replay 100%% BIT-EXACT ZERO-DRIFT SHA-256 MATCH (iter1 == iter7 == recorded)! (warm=2 bench=5 wall_p50=%.3fms submit_p50=%.3fms)",
				rep.total_wall.p50_ms, rep.cpu_submit.p50_ms);
		append(bench_buf);
	}

	// ---- STEP 4: Symlink-Immune Safe Cleanup & Abort Epoch Verification ----
	{
		const std::string protected_file = work_dir + "/user_save_keep.dat";
		if (std::FILE *fp = std::fopen(protected_file.c_str(), "wb")) {
			std::fwrite("KEEP", 1, 4, fp);
			std::fclose(fp);
		}
#if !defined(_WIN32)
		const std::string evil_symlink = work_dir + "/evil_link.rdcap";
		::unlink(evil_symlink.c_str());
		(void)::symlink(protected_file.c_str(), evil_symlink.c_str());
#endif
		const auto before = rd_capture_cleanup::scan_capture_dir(work_dir);
		const auto cleaned = rd_capture_cleanup::cleanup_capture_dir(work_dir);
		const auto after = rd_capture_cleanup::scan_capture_dir(work_dir);

		// Protected file MUST still exist untouched!
		std::FILE *check_fp = std::fopen(protected_file.c_str(), "rb");
		const bool protected_survived = (check_fp != nullptr);
		if (check_fp) {
			std::fclose(check_fp);
		}
		std::remove(protected_file.c_str());
#if !defined(_WIN32)
		::unlink((work_dir + "/evil_link.rdcap").c_str());
#endif
		if (!protected_survived || before.file_count < 2u || cleaned.files_removed < 2u || after.file_count != 0u) {
			append("FAIL: Symlink-immune cleanup verification failed!");
			if (r_summary) {
				*r_summary = log;
			}
			return false;
		}
		append("PASS: Symlink-immune cleanup removed " + std::to_string(cleaned.files_removed) +
				" capture artifacts (" + std::to_string(cleaned.bytes_freed) + " B), preserved non-whitelisted files & ignored symlinks!");
	}

	append("=== ALL --rd-replay --self-check CHECKS PASSED ===");
	if (r_summary) {
		*r_summary = log;
	}
	return true;
}

int run_rd_replay_cli(const std::vector<std::string> &p_args) {
	ReplayOptions opts{};
	for (size_t i = 0; i < p_args.size(); ++i) {
		const std::string &a = p_args[i];
		if (a == "--info") {
			opts.info_only = true;
		} else if (a == "--self-check") {
			opts.self_check = true;
		} else if (a == "--verify-sha256") {
			opts.verify_sha256 = true;
		} else if (a == "--prof") {
			opts.profile_host = true;
		} else if (a == "--dump-ppm" && i + 1 < p_args.size()) {
			opts.dump_ppm_path = p_args[++i];
		} else if (a == "--warm" && i + 1 < p_args.size()) {
			opts.warmup_iters = static_cast<uint32_t>(std::strtoul(p_args[++i].c_str(), nullptr, 10));
		} else if (a == "--bench" && i + 1 < p_args.size()) {
			opts.bench_iters = static_cast<uint32_t>(std::strtoul(p_args[++i].c_str(), nullptr, 10));
		} else if (a == "--clamp-profile" && i + 1 < p_args.size()) {
			opts.clamp_profile = p_args[++i];
		} else if (!a.empty() && a[0] != '-') {
			opts.input_path = a;
		}
	}

	if (opts.self_check) {
		return run_rd_replay_self_check() ? 0 : 1;
	}

	if (opts.input_path.empty()) {
		std::fprintf(stderr, "Usage: --rd-replay [--info | --self-check | <file.rdcap> [--dump-ppm out.ppm] [--verify-sha256] [--warm W] [--bench N] [--prof] [--clamp-profile mobile_tbdr]]\n");
		return 2;
	}

	ReplayReport rep = run_rd_replay(opts);
	if (!rep.ok) {
		std::fprintf(stderr, "[rd-replay] ERROR: %s\n", rep.error.c_str());
		return 1;
	}

	if (!opts.info_only) {
		std::printf("=== RD OFFLINE REPLAY RESULT (%s) ===\n", opts.input_path.c_str());
		std::printf("Bench (warm=%u bench=%u): cpu_submit min/p50/avg/p95 = %.3f / %.3f / %.3f / %.3f ms | wall = %.3f / %.3f / %.3f / %.3f ms",
				opts.warmup_iters, std::max<uint32_t>(1u, opts.bench_iters),
				rep.cpu_submit.min_ms, rep.cpu_submit.p50_ms, rep.cpu_submit.avg_ms, rep.cpu_submit.p95_ms,
				rep.total_wall.min_ms, rep.total_wall.p50_ms, rep.total_wall.avg_ms, rep.total_wall.p95_ms);
		if (opts.profile_host) {
			std::printf(" | gpu_total = %.3f / %.3f / %.3f / %.3f ms",
					rep.gpu_total.min_ms, rep.gpu_total.p50_ms, rep.gpu_total.avg_ms, rep.gpu_total.p95_ms);
		}
		std::printf("\n");
		if (!rep.replayed_sha256.empty()) {
			std::printf("Present %ux%u SHA-256: %s (expected=%s match=%s)\n",
					rep.present_width, rep.present_height,
					rep.replayed_sha256.c_str(), rep.expected_sha256.c_str(),
					rep.sha256_matched ? "YES" : "NO");
		}
		if (!rep.clamp_audit_report.empty()) {
			std::printf("%s", rep.clamp_audit_report.c_str());
		}
		if (!rep.host_prof_report.empty()) {
			std::printf("%s", rep.host_prof_report.c_str());
		}
	}
	return 0;
}

} // namespace rd_capture

#endif // RD_ENABLED
