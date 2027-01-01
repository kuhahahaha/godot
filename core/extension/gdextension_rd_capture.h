/**************************************************************************/
/*  gdextension_rd_capture.h                                              */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Pure-C GDExtension ABI for Dual-Frame Hardware GPU/CPU Profiler        */
/* (Frame F) + Self-Contained Streaming RD Frame Capture (Frame F+1) +    */
/* Triple Race-Free Abort + Symlink-Immune Safe Cleanup.                  */
/**************************************************************************/

#pragma once

#ifndef __cplusplus
#include <stdint.h>
#else
#include <cstdint>

extern "C" {
#endif

#define ANGE_RD_CAPTURE_ABI_VERSION_V1 1u

#define ANGE_RD_CAPTURE_SET_ENABLED_V1_PROC "ange_rd_capture_set_enabled_v1"
#define ANGE_RD_CAPTURE_REQUEST_V1_PROC "ange_rd_capture_request_v1"
#define ANGE_RD_CAPTURE_ABORT_V1_PROC "ange_rd_capture_abort_v1"
#define ANGE_RD_CAPTURE_STATUS_V1_PROC "ange_rd_capture_status_v1"
#define ANGE_RD_CAPTURE_SCAN_V1_PROC "ange_rd_capture_scan_v1"
#define ANGE_RD_CAPTURE_CLEANUP_V1_PROC "ange_rd_capture_cleanup_v1"

enum AngeRdCapturePhaseV1 {
	ANGE_RD_CAPTURE_PHASE_IDLE = 0u,
	ANGE_RD_CAPTURE_PHASE_WARMUP = 1u,
	ANGE_RD_CAPTURE_PHASE_FRAME_F = 2u,
	ANGE_RD_CAPTURE_PHASE_FRAME_F_WAIT = 3u,
	ANGE_RD_CAPTURE_PHASE_FRAME_F1 = 4u,
	ANGE_RD_CAPTURE_PHASE_FINALIZING = 5u,
};

typedef struct AngeRdCaptureRequestV1 {
	uint32_t abi_version;
	uint32_t struct_size;
	const char *output_dir_utf8;
	const char *label_utf8;
	uint32_t warmup_frames;
	uint32_t profile_only; // 0 = Dual-Frame (Frame F + Frame F+1 .rdcap), 1 = Frame F profile only
	uint64_t present_texture_rid; // 0 = auto-detect last drawn color attachment
	uint64_t texture_budget_bytes; // 0 = default 256 MiB
} AngeRdCaptureRequestV1;

typedef struct AngeRdCaptureStatusV1 {
	uint32_t abi_version;
	uint32_t struct_size;
	uint32_t enabled;
	uint32_t phase;
	uint64_t abort_epoch;
	uint64_t completed_captures;
	uint64_t aborted_captures;
	uint32_t last_present_width;
	uint32_t last_present_height;
	char last_output_path[512];
	char last_present_sha256[80];
	char last_error[256];
} AngeRdCaptureStatusV1;

typedef struct AngeRdCaptureDirStatsV1 {
	uint32_t abi_version;
	uint32_t struct_size;
	uint64_t file_count;
	uint64_t total_bytes;
} AngeRdCaptureDirStatsV1;

typedef struct AngeRdCaptureCleanupResultV1 {
	uint32_t abi_version;
	uint32_t struct_size;
	uint64_t files_removed;
	uint64_t bytes_freed;
	uint64_t errors;
} AngeRdCaptureCleanupResultV1;

#ifdef __cplusplus
} // extern "C"

void register_rd_capture_interfaces();
#endif
