/**************************************************************************/
/*  rd_capture_cleanup.cpp                                                */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Symlink-immune POSIX (O_NOFOLLOW + fstatat AT_SYMLINK_NOFOLLOW +       */
/* post-closedir unlinkat) and UTF-8 Win32 (FindFirstFileW + reparse      */
/* skip + DeleteFileW) sandbox cleanup implementation.                    */
/**************************************************************************/

#include "servers/rendering/rd_capture_cleanup.h"

#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace rd_capture_cleanup {

#if defined(_WIN32)
namespace {

static std::wstring utf8_to_wide(const std::string &p_s) {
	if (p_s.empty()) {
		return {};
	}
	const int n = MultiByteToWideChar(CP_UTF8, 0, p_s.data(), int(p_s.size()), nullptr, 0);
	if (n <= 0) {
		return {};
	}
	std::wstring w(size_t(n), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, p_s.data(), int(p_s.size()), w.data(), n);
	return w;
}

static std::string wide_to_utf8(const wchar_t *p_w) {
	if (!p_w || p_w[0] == L'\0') {
		return {};
	}
	const int n = WideCharToMultiByte(CP_UTF8, 0, p_w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 1) {
		return {};
	}
	std::string s(size_t(n - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, p_w, -1, s.data(), n - 1, nullptr, nullptr);
	return s;
}

} // namespace
#endif

DirStats scan_capture_dir(const std::string &p_dir_path) {
	DirStats stats{};
	if (p_dir_path.empty()) {
		return stats;
	}
#if defined(_WIN32)
	std::wstring wdir = utf8_to_wide(p_dir_path);
	if (wdir.empty()) {
		return stats;
	}
	const DWORD dir_attr = GetFileAttributesW(wdir.c_str());
	if (dir_attr == INVALID_FILE_ATTRIBUTES || (dir_attr & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
			(dir_attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
		return stats;
	}
	std::wstring pattern = wdir;
	if (pattern.back() != L'\\' && pattern.back() != L'/') {
		pattern.push_back(L'\\');
	}
	pattern.push_back(L'*');
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE) {
		return stats;
	}
	do {
		if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
				(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
			continue;
		}
		const std::string name_u8 = wide_to_utf8(fd.cFileName);
		if (!is_whitelisted_capture_file(name_u8.c_str())) {
			continue;
		}
		const uint64_t fsize = (uint64_t(fd.nFileSizeHigh) << 32) | uint64_t(fd.nFileSizeLow);
		stats.file_count++;
		stats.total_bytes += fsize;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
#else
	int dir_fd = ::open(p_dir_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	if (dir_fd < 0) {
		return stats;
	}
	int dup_fd = ::dup(dir_fd);
	if (dup_fd < 0) {
		::close(dir_fd);
		return stats;
	}
	DIR *dir = ::fdopendir(dup_fd);
	if (!dir) {
		::close(dup_fd);
		::close(dir_fd);
		return stats;
	}
	while (struct dirent *ent = ::readdir(dir)) {
		if (!is_whitelisted_capture_file(ent->d_name)) {
			continue;
		}
		struct stat st{};
		if (::fstatat(dir_fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			continue;
		}
		if (!S_ISREG(st.st_mode)) {
			continue;
		}
		stats.file_count++;
		if (st.st_size > 0) {
			stats.total_bytes += static_cast<uint64_t>(st.st_size);
		}
	}
	::closedir(dir);
	::close(dir_fd);
#endif
	return stats;
}

CleanupResult cleanup_capture_dir(const std::string &p_dir_path) {
	CleanupResult res{};
	if (p_dir_path.empty()) {
		return res;
	}
#if defined(_WIN32)
	std::wstring wdir = utf8_to_wide(p_dir_path);
	if (wdir.empty()) {
		return res;
	}
	const DWORD dir_attr = GetFileAttributesW(wdir.c_str());
	if (dir_attr == INVALID_FILE_ATTRIBUTES || (dir_attr & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
			(dir_attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
		return res;
	}
	std::wstring base = wdir;
	if (base.back() != L'\\' && base.back() != L'/') {
		base.push_back(L'\\');
	}
	std::wstring pattern = base + L'*';
	struct Target {
		std::wstring path;
		uint64_t size = 0;
	};
	std::vector<Target> targets;
	WIN32_FIND_DATAW fd{};
	HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE) {
		return res;
	}
	do {
		if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
				(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
			continue;
		}
		const std::string name_u8 = wide_to_utf8(fd.cFileName);
		if (!is_whitelisted_capture_file(name_u8.c_str())) {
			continue;
		}
		const uint64_t fsize = (uint64_t(fd.nFileSizeHigh) << 32) | uint64_t(fd.nFileSizeLow);
		targets.push_back({ base + fd.cFileName, fsize });
	} while (FindNextFileW(h, &fd));
	FindClose(h);

	for (const Target &t : targets) {
		const DWORD attr = GetFileAttributesW(t.path.c_str());
		if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
				(attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
			continue;
		}
		if (DeleteFileW(t.path.c_str())) {
			res.files_removed++;
			res.bytes_freed += t.size;
		} else if (GetLastError() != ERROR_FILE_NOT_FOUND) {
			res.errors++;
		}
	}
#else
	int dir_fd = ::open(p_dir_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	if (dir_fd < 0) {
		return res;
	}
	int dup_fd = ::dup(dir_fd);
	if (dup_fd < 0) {
		::close(dir_fd);
		return res;
	}
	DIR *dir = ::fdopendir(dup_fd);
	if (!dir) {
		::close(dup_fd);
		::close(dir_fd);
		return res;
	}

	struct Target {
		std::string name;
		uint64_t size = 0;
	};
	std::vector<Target> targets;
	while (struct dirent *ent = ::readdir(dir)) {
		if (!is_whitelisted_capture_file(ent->d_name)) {
			continue;
		}
		struct stat st{};
		if (::fstatat(dir_fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			continue;
		}
		if (!S_ISREG(st.st_mode)) {
			continue;
		}
		targets.push_back({ std::string(ent->d_name), st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0u });
	}
	// Close directory stream BEFORE unlinking so enumeration order cannot be perturbed.
	::closedir(dir);

	for (const Target &t : targets) {
		struct stat st{};
		if (::fstatat(dir_fd, t.name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
			continue;
		}
		if (!S_ISREG(st.st_mode)) {
			continue;
		}
		if (::unlinkat(dir_fd, t.name.c_str(), 0) == 0) {
			res.files_removed++;
			res.bytes_freed += t.size;
		} else if (errno != ENOENT) {
			res.errors++;
		}
	}
	::close(dir_fd);
#endif
	return res;
}

} // namespace rd_capture_cleanup
