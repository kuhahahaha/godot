/**************************************************************************/
/*  rd_capture_cleanup.h                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Zero-dependency, symlink-immune sandbox storage scanner & cleanup      */
/* utility for dual-frame capture artifacts (*.rdcap, *.rdcap.tmp,        */
/* rd_prof_snap_*, rd_replay_*.ppm).                                      */
/* NOTE: Implementation lives in rd_capture_cleanup.cpp so <windows.h>    */
/* never leaks Win32 macros into Godot headers.                           */
/**************************************************************************/

#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace rd_capture_cleanup {

struct DirStats {
	uint64_t file_count = 0;
	uint64_t total_bytes = 0;
};

struct CleanupResult {
	uint64_t files_removed = 0;
	uint64_t bytes_freed = 0;
	uint64_t errors = 0;
};

inline bool has_prefix(const char *p_name, const char *p_prefix) {
	if (!p_name || !p_prefix) {
		return false;
	}
	const size_t n = std::strlen(p_prefix);
	return std::strncmp(p_name, p_prefix, n) == 0;
}

inline bool has_suffix(const char *p_name, const char *p_suffix) {
	if (!p_name || !p_suffix) {
		return false;
	}
	const size_t name_len = std::strlen(p_name);
	const size_t suf_len = std::strlen(p_suffix);
	if (name_len < suf_len) {
		return false;
	}
	return std::memcmp(p_name + (name_len - suf_len), p_suffix, suf_len) == 0;
}

// Strict filename whitelist: never touches game assets, saves, shader caches, or keys.
inline bool is_whitelisted_capture_file(const char *p_name) {
	if (!p_name || p_name[0] == '\0') {
		return false;
	}
	if (std::strcmp(p_name, ".") == 0 || std::strcmp(p_name, "..") == 0) {
		return false;
	}
	if (std::strchr(p_name, '/') != nullptr || std::strchr(p_name, '\\') != nullptr) {
		return false;
	}
	if (has_suffix(p_name, ".rdcap") || has_suffix(p_name, ".rdcap.tmp")) {
		return true;
	}
	if (has_prefix(p_name, "rd_prof_snap_") && (has_suffix(p_name, ".txt") || has_suffix(p_name, ".txt.tmp"))) {
		return true;
	}
	if (has_prefix(p_name, "rd_replay_") && has_suffix(p_name, ".ppm")) {
		return true;
	}
	return false;
}

DirStats scan_capture_dir(const std::string &p_dir_path);
CleanupResult cleanup_capture_dir(const std::string &p_dir_path);

} // namespace rd_capture_cleanup
