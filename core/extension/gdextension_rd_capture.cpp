/**************************************************************************/
/*  gdextension_rd_capture.cpp                                            */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Pure-C GDExtension ABI implementation for Dual-Frame Capture & Replay. */
/**************************************************************************/

#include "core/extension/gdextension_rd_capture.h"

#include "core/extension/gdextension.h"
#include "servers/rendering/rd_capture_cleanup.h"

#ifdef RD_ENABLED
#include "servers/rendering/rd_frame_capture.h"
#include "servers/rendering/rendering_device.h"
#endif

#include <cstring>

namespace {

static void copy_cstr(char *p_dst, size_t p_cap, const std::string &p_src) {
	if (!p_dst || p_cap == 0) {
		return;
	}
	const size_t n = p_src.size() < (p_cap - 1u) ? p_src.size() : (p_cap - 1u);
	if (n > 0) {
		std::memcpy(p_dst, p_src.data(), n);
	}
	p_dst[n] = '\0';
}

static int32_t ange_rd_capture_set_enabled_v1(uint32_t p_enabled) {
#ifdef RD_ENABLED
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd != nullptr) {
		rd->rd_capture_set_enabled(p_enabled != 0u);
		return int32_t(OK);
	}
	rd_capture::g_rd_cap_enabled.store(p_enabled != 0u, std::memory_order_seq_cst);
	if (p_enabled == 0u) {
		rd_capture::g_rd_cap_abort_req.store(true, std::memory_order_seq_cst);
		rd_capture::g_rd_cap_abort_epoch.fetch_add(1u, std::memory_order_seq_cst);
	}
	return int32_t(OK);
#else
	(void)p_enabled;
	return int32_t(ERR_UNAVAILABLE);
#endif
}

static int32_t ange_rd_capture_request_v1(const AngeRdCaptureRequestV1 *p_req) {
	if (!p_req || p_req->abi_version != ANGE_RD_CAPTURE_ABI_VERSION_V1 || p_req->struct_size != sizeof(AngeRdCaptureRequestV1)) {
		return int32_t(ERR_INVALID_PARAMETER);
	}
	if (!p_req->output_dir_utf8 || p_req->output_dir_utf8[0] == '\0') {
		return int32_t(ERR_INVALID_PARAMETER);
	}
#ifdef RD_ENABLED
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd == nullptr) {
		return int32_t(ERR_UNAVAILABLE);
	}
	rd_capture::SnapshotRequest req{};
	req.output_dir = p_req->output_dir_utf8;
	req.label = (p_req->label_utf8 && p_req->label_utf8[0] != '\0') ? std::string(p_req->label_utf8) : std::string("snapshot");
	req.warmup_frames = p_req->warmup_frames;
	req.profile_only = (p_req->profile_only != 0u);
	req.present_texture_rid = p_req->present_texture_rid;
	if (p_req->texture_budget_bytes > 0u) {
		req.texture_budget_bytes = p_req->texture_budget_bytes;
	}
	return rd->rd_capture_request_snapshot(req) ? int32_t(OK) : int32_t(ERR_BUSY);
#else
	return int32_t(ERR_UNAVAILABLE);
#endif
}

static int32_t ange_rd_capture_abort_v1(uint32_t p_timeout_ms) {
#ifdef RD_ENABLED
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const uint32_t timeout = p_timeout_ms > 0u ? p_timeout_ms : 250u;
	if (rd != nullptr) {
		rd->rd_capture_abort(timeout);
		return int32_t(OK);
	}
	rd_capture::g_rd_cap_abort_req.store(true, std::memory_order_seq_cst);
	rd_capture::g_rd_cap_abort_epoch.fetch_add(1u, std::memory_order_seq_cst);
	return int32_t(OK);
#else
	(void)p_timeout_ms;
	return int32_t(ERR_UNAVAILABLE);
#endif
}

static int32_t ange_rd_capture_status_v1(AngeRdCaptureStatusV1 *r_out) {
	if (!r_out || r_out->abi_version != ANGE_RD_CAPTURE_ABI_VERSION_V1 || r_out->struct_size != sizeof(AngeRdCaptureStatusV1)) {
		return int32_t(ERR_INVALID_PARAMETER);
	}
	const uint32_t v = r_out->abi_version;
	const uint32_t sz = r_out->struct_size;
	std::memset(r_out, 0, sizeof(AngeRdCaptureStatusV1));
	r_out->abi_version = v;
	r_out->struct_size = sz;
#ifdef RD_ENABLED
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd == nullptr) {
		r_out->enabled = rd_capture::g_rd_cap_enabled.load(std::memory_order_acquire) ? 1u : 0u;
		r_out->abort_epoch = rd_capture::g_rd_cap_abort_epoch.load(std::memory_order_acquire);
		return int32_t(OK);
	}
	const rd_capture::CaptureStatus st = rd->rd_capture_get_status();
	r_out->enabled = st.enabled ? 1u : 0u;
	r_out->phase = uint32_t(st.phase);
	r_out->abort_epoch = st.abort_epoch;
	r_out->completed_captures = st.completed_captures;
	r_out->aborted_captures = st.aborted_captures;
	r_out->last_present_width = st.last_present_width;
	r_out->last_present_height = st.last_present_height;
	copy_cstr(r_out->last_output_path, sizeof(r_out->last_output_path), st.last_output_path);
	copy_cstr(r_out->last_present_sha256, sizeof(r_out->last_present_sha256), st.last_present_sha256);
	copy_cstr(r_out->last_error, sizeof(r_out->last_error), st.last_error);
	return int32_t(OK);
#else
	return int32_t(ERR_UNAVAILABLE);
#endif
}

static int32_t ange_rd_capture_scan_v1(const char *p_dir_utf8, AngeRdCaptureDirStatsV1 *r_out) {
	if (!p_dir_utf8 || p_dir_utf8[0] == '\0' || !r_out ||
			r_out->abi_version != ANGE_RD_CAPTURE_ABI_VERSION_V1 || r_out->struct_size != sizeof(AngeRdCaptureDirStatsV1)) {
		return int32_t(ERR_INVALID_PARAMETER);
	}
	const auto stats = rd_capture_cleanup::scan_capture_dir(p_dir_utf8);
	r_out->file_count = stats.file_count;
	r_out->total_bytes = stats.total_bytes;
	return int32_t(OK);
}

static int32_t ange_rd_capture_cleanup_v1(const char *p_dir_utf8, AngeRdCaptureCleanupResultV1 *r_out) {
	if (!p_dir_utf8 || p_dir_utf8[0] == '\0' || !r_out ||
			r_out->abi_version != ANGE_RD_CAPTURE_ABI_VERSION_V1 || r_out->struct_size != sizeof(AngeRdCaptureCleanupResultV1)) {
		return int32_t(ERR_INVALID_PARAMETER);
	}
	// Safety invariant: always abort any in-flight capture BEFORE cleaning sandbox artifacts!
#ifdef RD_ENABLED
	ange_rd_capture_abort_v1(250u);
#endif
	const auto res = rd_capture_cleanup::cleanup_capture_dir(p_dir_utf8);
	r_out->files_removed = res.files_removed;
	r_out->bytes_freed = res.bytes_freed;
	r_out->errors = res.errors;
	return int32_t(OK);
}

} // namespace

void register_rd_capture_interfaces() {
	GDExtension::register_interface_function(
			ANGE_RD_CAPTURE_SET_ENABLED_V1_PROC,
			reinterpret_cast<GDExtensionInterfaceFunctionPtr>(&ange_rd_capture_set_enabled_v1));
	GDExtension::register_interface_function(
			ANGE_RD_CAPTURE_REQUEST_V1_PROC,
			reinterpret_cast<GDExtensionInterfaceFunctionPtr>(&ange_rd_capture_request_v1));
	GDExtension::register_interface_function(
			ANGE_RD_CAPTURE_ABORT_V1_PROC,
			reinterpret_cast<GDExtensionInterfaceFunctionPtr>(&ange_rd_capture_abort_v1));
	GDExtension::register_interface_function(
			ANGE_RD_CAPTURE_STATUS_V1_PROC,
			reinterpret_cast<GDExtensionInterfaceFunctionPtr>(&ange_rd_capture_status_v1));
	GDExtension::register_interface_function(
			ANGE_RD_CAPTURE_SCAN_V1_PROC,
			reinterpret_cast<GDExtensionInterfaceFunctionPtr>(&ange_rd_capture_scan_v1));
	GDExtension::register_interface_function(
			ANGE_RD_CAPTURE_CLEANUP_V1_PROC,
			reinterpret_cast<GDExtensionInterfaceFunctionPtr>(&ange_rd_capture_cleanup_v1));
}
