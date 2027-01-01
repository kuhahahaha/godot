/**************************************************************************/
/*  rd_capture_format.cpp                                                 */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#include "rd_capture_format.h"

#include "core/crypto/crypto_core.h"

#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace rd_capture {

namespace {

int64_t portable_ftell64(std::FILE *p_fp) {
#if defined(_WIN32)
	return _ftelli64(p_fp);
#else
	return static_cast<int64_t>(::ftello(p_fp));
#endif
}

bool portable_fseek64(std::FILE *p_fp, int64_t p_offset, int p_origin) {
#if defined(_WIN32)
	return _fseeki64(p_fp, p_offset, p_origin) == 0;
#else
	return ::fseeko(p_fp, static_cast<off_t>(p_offset), p_origin) == 0;
#endif
}

#if defined(_WIN32)
std::wstring utf8_to_wide_fmt(const std::string &p_utf8) {
	if (p_utf8.empty()) {
		return std::wstring();
	}
	const int n = MultiByteToWideChar(CP_UTF8, 0, p_utf8.data(), static_cast<int>(p_utf8.size()), nullptr, 0);
	if (n <= 0) {
		return std::wstring();
	}
	std::wstring out(static_cast<size_t>(n), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, p_utf8.data(), static_cast<int>(p_utf8.size()), out.data(), n);
	return out;
}
#endif

void portable_unlink(const std::string &p_path) {
	if (p_path.empty()) {
		return;
	}
#if defined(_WIN32)
	const std::wstring wp = utf8_to_wide_fmt(p_path);
	if (!wp.empty()) {
		DeleteFileW(wp.c_str());
	} else {
		_unlink(p_path.c_str());
	}
#else
	::unlink(p_path.c_str());
#endif
}

bool portable_rename_replace(const std::string &p_src, const std::string &p_dst) {
#if defined(_WIN32)
	const std::wstring wsrc = utf8_to_wide_fmt(p_src);
	const std::wstring wdst = utf8_to_wide_fmt(p_dst);
	if (!wsrc.empty() && !wdst.empty()) {
		return MoveFileExW(wsrc.c_str(), wdst.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
	}
	return std::rename(p_src.c_str(), p_dst.c_str()) == 0;
#else
	return std::rename(p_src.c_str(), p_dst.c_str()) == 0;
#endif
}

} // namespace

uint64_t hash_block_nz(const uint8_t *p_data, size_t p_len, bool &r_nonzero) {
	uint64_t acc0 = 0x9E3779B97F4A7C15ull;
	uint64_t acc1 = 0xBF58476D1CE4E5B9ull;
	uint64_t acc2 = 0x94D049BB133111EBull;
	uint64_t acc3 = 0xD6E8FEB86659FD93ull;
	uint64_t nz_or = 0ull;

	size_t i = 0;
	for (; i + 32 <= p_len; i += 32) {
		uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
		std::memcpy(&w0, p_data + i + 0, 8);
		std::memcpy(&w1, p_data + i + 8, 8);
		std::memcpy(&w2, p_data + i + 16, 8);
		std::memcpy(&w3, p_data + i + 24, 8);
		nz_or |= (w0 | w1 | w2 | w3);
		acc0 = (acc0 ^ w0) * 0x100000001B3ull;
		acc1 = (acc1 ^ w1) * 0x100000001B3ull;
		acc2 = (acc2 ^ w2) * 0x100000001B3ull;
		acc3 = (acc3 ^ w3) * 0x100000001B3ull;
	}
	for (; i + 8 <= p_len; i += 8) {
		uint64_t w = 0;
		std::memcpy(&w, p_data + i, 8);
		nz_or |= w;
		acc0 = (acc0 ^ w) * 0x100000001B3ull;
	}
	for (; i < p_len; ++i) {
		const uint64_t b = p_data[i];
		nz_or |= b;
		acc1 = (acc1 ^ b) * 0x100000001B3ull;
	}

	r_nonzero = (nz_or != 0ull);
	uint64_t h = acc0 ^ (acc1 * 0x9E3779B97F4A7C15ull) ^ (acc2 * 0xBF58476D1CE4E5B9ull) ^ (acc3 * 0x94D049BB133111EBull);
	h ^= h >> 30;
	h *= 0xBF58476D1CE4E5B9ull;
	h ^= h >> 27;
	h *= 0x94D049BB133111EBull;
	h ^= h >> 31;
	return h;
}

std::string compute_layout_fingerprint() {
	char buf[256];
	std::snprintf(buf, sizeof(buf),
			"rdcap_v%u|fh=%zu|ch=%zu|page=%u|cmd_abi=2|rsrc_abi=1|pipe_abi=1|shdr_abi=2",
			kFormatVersion, sizeof(FileHeader), sizeof(ChunkHeader), kPageSize);
	return std::string(buf);
}

std::string sha256_hex(const uint8_t *p_data, size_t p_len) {
	unsigned char digest[32] = {};
	CryptoCore::sha256(p_data, p_len, digest);
	static constexpr char kHex[] = "0123456789abcdef";
	std::string out(64, '0');
	for (size_t i = 0; i < 32; ++i) {
		out[i * 2 + 0] = kHex[(digest[i] >> 4) & 0xFu];
		out[i * 2 + 1] = kHex[digest[i] & 0xFu];
	}
	return out;
}

// ---- ByteWriter / ByteReader ----

void ByteWriter::write_u32(uint32_t v) {
	const uint8_t b[4] = {
		uint8_t(v & 0xFFu),
		uint8_t((v >> 8) & 0xFFu),
		uint8_t((v >> 16) & 0xFFu),
		uint8_t((v >> 24) & 0xFFu),
	};
	buf_.insert(buf_.end(), b, b + 4);
}

void ByteWriter::write_u64(uint64_t v) {
	write_u32(uint32_t(v & 0xFFFFFFFFull));
	write_u32(uint32_t((v >> 32) & 0xFFFFFFFFull));
}

void ByteWriter::write_f32(float v) {
	uint32_t bits = 0;
	std::memcpy(&bits, &v, sizeof(bits));
	write_u32(bits);
}

void ByteWriter::write_bytes(const void *p_data, size_t p_len) {
	if (p_len == 0) {
		return;
	}
	const uint8_t *src = static_cast<const uint8_t *>(p_data);
	buf_.insert(buf_.end(), src, src + p_len);
}

void ByteWriter::write_string(const std::string &p_s) {
	write_u32(static_cast<uint32_t>(p_s.size()));
	if (!p_s.empty()) {
		write_bytes(p_s.data(), p_s.size());
	}
}

bool ByteReader::read_u8(uint8_t &r_v) {
	if (remaining() < 1) {
		return false;
	}
	r_v = data_[pos_++];
	return true;
}

bool ByteReader::read_u32(uint32_t &r_v) {
	if (remaining() < 4) {
		return false;
	}
	r_v = uint32_t(data_[pos_ + 0]) |
			(uint32_t(data_[pos_ + 1]) << 8) |
			(uint32_t(data_[pos_ + 2]) << 16) |
			(uint32_t(data_[pos_ + 3]) << 24);
	pos_ += 4;
	return true;
}

bool ByteReader::read_u64(uint64_t &r_v) {
	uint32_t lo = 0, hi = 0;
	if (!read_u32(lo) || !read_u32(hi)) {
		return false;
	}
	r_v = uint64_t(lo) | (uint64_t(hi) << 32);
	return true;
}

bool ByteReader::read_f32(float &r_v) {
	uint32_t bits = 0;
	if (!read_u32(bits)) {
		return false;
	}
	std::memcpy(&r_v, &bits, sizeof(r_v));
	return true;
}

bool ByteReader::read_bytes(void *p_dst, size_t p_len) {
	if (remaining() < p_len) {
		return false;
	}
	if (p_len > 0) {
		std::memcpy(p_dst, data_ + pos_, p_len);
		pos_ += p_len;
	}
	return true;
}

bool ByteReader::read_string(std::string &r_s) {
	uint32_t len = 0;
	if (!read_u32(len) || remaining() < len) {
		return false;
	}
	r_s.assign(reinterpret_cast<const char *>(data_ + pos_), len);
	pos_ += len;
	return true;
}

bool ByteReader::skip(size_t p_len) {
	if (remaining() < p_len) {
		return false;
	}
	pos_ += p_len;
	return true;
}

// ---- StreamWriter ----

StreamWriter::~StreamWriter() {
	if (fp_ || zstream_) {
		abort_and_discard();
	}
}

bool StreamWriter::check_abort() {
	if (aborted_) {
		return true;
	}
	if (should_abort_ && should_abort_()) {
		aborted_ = true;
		return true;
	}
	return false;
}

bool StreamWriter::open(const std::string &p_final_path, AbortPredicate p_should_abort) {
	abort_and_discard();
	should_abort_ = std::move(p_should_abort);
	aborted_ = false;
	if (check_abort() || p_final_path.empty()) {
		return false;
	}
	final_path_ = p_final_path;
	temp_path_ = p_final_path + ".tmp";
	fp_ = std::fopen(temp_path_.c_str(), "wb");
	if (!fp_) {
		final_path_.clear();
		temp_path_.clear();
		return false;
	}
	FileHeader fh{};
	std::memcpy(fh.magic, kFileMagic, sizeof(kFileMagic));
	fh.version = kFormatVersion;
	fh.pad = 0;
	if (std::fwrite(&fh, sizeof(fh), 1, fp_) != 1) {
		abort_and_discard();
		return false;
	}
	return true;
}

bool StreamWriter::begin_chunk(uint32_t p_tag, Codec p_codec, uint32_t p_submit_idx) {
	if (!fp_ || in_chunk_ || check_abort()) {
		return false;
	}
	const int64_t off = portable_ftell64(fp_);
	if (off < 0) {
		return false;
	}
	chunk_header_offset_ = static_cast<uint64_t>(off);
	active_header_ = {};
	active_header_.tag = p_tag;
	active_header_.codec = static_cast<uint32_t>(p_codec);
	active_header_.raw_size = 0;
	active_header_.stored_size = 0;
	active_header_.submit_index = p_submit_idx;
	active_header_.pad = 0;

	if (std::fwrite(&active_header_, sizeof(active_header_), 1, fp_) != 1) {
		return false;
	}

	if (p_codec == CODEC_ZLIB) {
		z_stream *zs = new z_stream();
		std::memset(zs, 0, sizeof(z_stream));
		// Fast compression level 1 keeps mobile capture latency minimal while achieving 5-15x shrink.
		if (deflateInit(zs, 1) != Z_OK) {
			delete zs;
			return false;
		}
		zstream_ = zs;
		if (zlib_out_buf_.size() < kZlibOutBufBytes) {
			zlib_out_buf_.resize(kZlibOutBufBytes);
		}
	}
	in_chunk_ = true;
	return true;
}

bool StreamWriter::flush_zlib(bool p_finish) {
	z_stream *zs = static_cast<z_stream *>(zstream_);
	if (!zs) {
		return false;
	}
	const int flush_mode = p_finish ? Z_FINISH : Z_NO_FLUSH;
	for (;;) {
		zs->next_out = zlib_out_buf_.data();
		zs->avail_out = static_cast<uInt>(zlib_out_buf_.size());
		const int ret = deflate(zs, flush_mode);
		if (ret == Z_STREAM_ERROR) {
			return false;
		}
		const size_t have = zlib_out_buf_.size() - zs->avail_out;
		if (have > 0) {
			if (std::fwrite(zlib_out_buf_.data(), 1, have, fp_) != have) {
				return false;
			}
			active_header_.stored_size += have;
		}
		if (p_finish) {
			if (ret == Z_STREAM_END) {
				return true;
			}
			if (have == 0 && zs->avail_out > 0) {
				return false;
			}
		} else {
			if (zs->avail_in == 0 && zs->avail_out > 0) {
				return true;
			}
		}
	}
}

bool StreamWriter::write_chunk_bytes(const void *p_data, size_t p_len) {
	if (!fp_ || !in_chunk_ || check_abort()) {
		return false;
	}
	if (p_len == 0) {
		return true;
	}
	active_header_.raw_size += p_len;
	if (active_header_.codec == CODEC_RAW) {
		if (std::fwrite(p_data, 1, p_len, fp_) != p_len) {
			return false;
		}
		active_header_.stored_size += p_len;
		return true;
	}
	z_stream *zs = static_cast<z_stream *>(zstream_);
	const uint8_t *ptr = static_cast<const uint8_t *>(p_data);
	size_t rem = p_len;
	while (rem > 0) {
		if (check_abort()) {
			return false;
		}
		const uInt step = static_cast<uInt>(std::min<size_t>(rem, 1u << 20));
		zs->next_in = const_cast<Bytef *>(ptr);
		zs->avail_in = step;
		if (!flush_zlib(false)) {
			return false;
		}
		ptr += step;
		rem -= step;
	}
	return true;
}

bool StreamWriter::end_chunk() {
	if (!fp_ || !in_chunk_) {
		return false;
	}
	bool ok = !check_abort();
	if (active_header_.codec == CODEC_ZLIB && zstream_) {
		if (ok) {
			ok = flush_zlib(true);
		}
		z_stream *zs = static_cast<z_stream *>(zstream_);
		deflateEnd(zs);
		delete zs;
		zstream_ = nullptr;
	}
	in_chunk_ = false;
	if (!ok) {
		return false;
	}
	const int64_t end_off = portable_ftell64(fp_);
	if (end_off < 0) {
		return false;
	}
	if (!portable_fseek64(fp_, static_cast<int64_t>(chunk_header_offset_), SEEK_SET)) {
		return false;
	}
	if (std::fwrite(&active_header_, sizeof(active_header_), 1, fp_) != 1) {
		return false;
	}
	if (!portable_fseek64(fp_, end_off, SEEK_SET)) {
		return false;
	}
	return true;
}

bool StreamWriter::write_chunk(uint32_t p_tag, Codec p_codec, uint32_t p_submit_idx, const void *p_data, size_t p_len) {
	if (!begin_chunk(p_tag, p_codec, p_submit_idx)) {
		return false;
	}
	if (p_len > 0 && !write_chunk_bytes(p_data, p_len)) {
		end_chunk();
		return false;
	}
	return end_chunk();
}

bool StreamWriter::write_sparse_resource_chunk(uint32_t p_tag, uint32_t p_submit_idx, const void *p_prefix, size_t p_prefix_len,
		const uint8_t *p_data, size_t p_len, std::vector<uint64_t> *r_page_hashes) {
	if (!begin_chunk(p_tag, CODEC_ZLIB, p_submit_idx)) {
		return false;
	}
	if (p_prefix_len > 0 && !write_chunk_bytes(p_prefix, p_prefix_len)) {
		end_chunk();
		return false;
	}
	if (run_buf_.capacity() < kStreamRunBufBytes) {
		run_buf_.reserve(kStreamRunBufBytes);
	}
	run_buf_.clear();
	uint64_t run_start_off = 0;

	auto flush_run = [&]() -> bool {
		if (run_buf_.empty()) {
			return true;
		}
		ByteWriter hdr;
		hdr.write_u64(run_start_off);
		hdr.write_u64(static_cast<uint64_t>(run_buf_.size()));
		if (!write_chunk_bytes(hdr.data(), hdr.size()) ||
				!write_chunk_bytes(run_buf_.data(), run_buf_.size())) {
			return false;
		}
		run_buf_.clear();
		return true;
	};

	const size_t page_count = (p_len + kPageSize - 1) / kPageSize;
	if (r_page_hashes) {
		r_page_hashes->clear();
		r_page_hashes->reserve(page_count);
	}

	for (size_t pg = 0; pg < page_count; ++pg) {
		// Check abort every 64 pages (~256 KiB) to stay ultra-responsive without overhead.
		if ((pg & 63u) == 0u && check_abort()) {
			end_chunk();
			return false;
		}
		const size_t off = pg * kPageSize;
		const size_t chunk_len = std::min<size_t>(kPageSize, p_len - off);
		bool nonzero = false;
		const uint64_t h = hash_block_nz(p_data + off, chunk_len, nonzero);
		if (r_page_hashes) {
			r_page_hashes->push_back(h);
		}
		if (!nonzero) {
			if (!flush_run()) {
				end_chunk();
				return false;
			}
			continue;
		}
		if (run_buf_.empty()) {
			run_start_off = static_cast<uint64_t>(off);
		}
		if (run_buf_.size() + chunk_len > kStreamRunBufBytes) {
			if (!flush_run()) {
				end_chunk();
				return false;
			}
			run_start_off = static_cast<uint64_t>(off);
		}
		run_buf_.insert(run_buf_.end(), p_data + off, p_data + off + chunk_len);
	}

	if (!flush_run()) {
		end_chunk();
		return false;
	}
	// Stream terminator: {0, 0}.
	ByteWriter term;
	term.write_u64(0);
	term.write_u64(0);
	if (!write_chunk_bytes(term.data(), term.size())) {
		end_chunk();
		return false;
	}
	return end_chunk();
}

bool StreamWriter::finish_and_commit() {
	if (!fp_) {
		return false;
	}
	if (in_chunk_) {
		if (!end_chunk()) {
			abort_and_discard();
			return false;
		}
	}
	if (std::fflush(fp_) != 0) {
		abort_and_discard();
		return false;
	}
	std::fclose(fp_);
	fp_ = nullptr;

	// Pre-rename abort check.
	if (check_abort()) {
		portable_unlink(temp_path_);
		temp_path_.clear();
		return false;
	}

	if (!portable_rename_replace(temp_path_, final_path_)) {
		portable_unlink(temp_path_);
		temp_path_.clear();
		return false;
	}
	temp_path_.clear();

	// Post-rename abort double-check: if aborted during rename(), immediately unlink
	// final_path so no orphaned 100+ MB file can survive after sandbox cleanup.
	if (check_abort()) {
		portable_unlink(final_path_);
		return false;
	}
	return true;
}

void StreamWriter::abort_and_discard() {
	aborted_ = true;
	if (zstream_) {
		z_stream *zs = static_cast<z_stream *>(zstream_);
		deflateEnd(zs);
		delete zs;
		zstream_ = nullptr;
	}
	in_chunk_ = false;
	if (fp_) {
		std::fclose(fp_);
		fp_ = nullptr;
	}
	if (!temp_path_.empty()) {
		portable_unlink(temp_path_);
		temp_path_.clear();
	}
}

// ---- StreamReader ----

StreamReader::~StreamReader() {
	close();
}

void StreamReader::close() {
	if (fp_) {
		std::fclose(fp_);
		fp_ = nullptr;
	}
}

bool StreamReader::read_chunk_payload(const ChunkIndexEntry &p_entry, std::vector<uint8_t> &r_out) {
	r_out.clear();
	if (!fp_) {
		return false;
	}
	constexpr uint64_t kMaxChunkBytes = 512ull * 1024ull * 1024ull; // 512 MiB hard safety cap
	if (p_entry.header.raw_size > kMaxChunkBytes || p_entry.header.stored_size > kMaxChunkBytes) {
		return false;
	}
	if (!portable_fseek64(fp_, static_cast<int64_t>(p_entry.payload_file_offset), SEEK_SET)) {
		return false;
	}
	if (p_entry.header.codec == CODEC_RAW) {
		if (p_entry.header.raw_size != p_entry.header.stored_size) {
			return false;
		}
		r_out.resize(static_cast<size_t>(p_entry.header.raw_size));
		if (r_out.empty()) {
			return true;
		}
		return std::fread(r_out.data(), 1, r_out.size(), fp_) == r_out.size();
	}
	if (p_entry.header.codec != CODEC_ZLIB) {
		return false;
	}
	if (p_entry.header.stored_size > static_cast<uint64_t>(UINT32_MAX) || p_entry.header.raw_size > static_cast<uint64_t>(UINT32_MAX)) {
		return false;
	}
	std::vector<uint8_t> comp(static_cast<size_t>(p_entry.header.stored_size));
	if (!comp.empty() && std::fread(comp.data(), 1, comp.size(), fp_) != comp.size()) {
		return false;
	}
	r_out.resize(static_cast<size_t>(p_entry.header.raw_size));
	if (r_out.empty()) {
		return true;
	}
	z_stream zs{};
	if (inflateInit(&zs) != Z_OK) {
		r_out.clear();
		return false;
	}
	zs.next_in = comp.data();
	zs.avail_in = static_cast<uInt>(comp.size());
	zs.next_out = r_out.data();
	zs.avail_out = static_cast<uInt>(r_out.size());
	const int ret = inflate(&zs, Z_FINISH);
	const bool ok = (ret == Z_STREAM_END && zs.total_out == p_entry.header.raw_size);
	inflateEnd(&zs);
	if (!ok) {
		r_out.clear();
	}
	return ok;
}

bool StreamReader::open(const std::string &p_path, FileSummary &r_summary) {
	close();
	r_summary = {};
	fp_ = std::fopen(p_path.c_str(), "rb");
	if (!fp_) {
		r_summary.error = "Failed to open file: " + p_path;
		return false;
	}
	if (!portable_fseek64(fp_, 0, SEEK_END)) {
		r_summary.error = "Failed to seek file end";
		close();
		return false;
	}
	const int64_t fsz = portable_ftell64(fp_);
	if (fsz < static_cast<int64_t>(sizeof(FileHeader))) {
		r_summary.error = "File smaller than RDCAP header";
		close();
		return false;
	}
	r_summary.file_size = static_cast<uint64_t>(fsz);
	portable_fseek64(fp_, 0, SEEK_SET);

	FileHeader fh{};
	if (std::fread(&fh, sizeof(fh), 1, fp_) != 1) {
		r_summary.error = "Failed to read FileHeader";
		close();
		return false;
	}
	if (std::memcmp(fh.magic, kFileMagic, sizeof(kFileMagic)) != 0) {
		r_summary.error = "Invalid RDCAP magic";
		close();
		return false;
	}
	r_summary.version = fh.version;
	if (fh.version != kFormatVersion) {
		r_summary.error = "Unsupported RDCAP version";
		close();
		return false;
	}

	uint64_t cursor = sizeof(FileHeader);
	while (cursor + sizeof(ChunkHeader) <= r_summary.file_size) {
		if (!portable_fseek64(fp_, static_cast<int64_t>(cursor), SEEK_SET)) {
			r_summary.error = "Seek failed while indexing chunks";
			close();
			return false;
		}
		ChunkHeader ch{};
		if (std::fread(&ch, sizeof(ch), 1, fp_) != 1) {
			break;
		}
		const uint64_t payload_off = cursor + sizeof(ChunkHeader);
		if (payload_off > r_summary.file_size || ch.stored_size > r_summary.file_size - payload_off) {
			r_summary.error = "Truncated chunk payload";
			close();
			return false;
		}
		ChunkIndexEntry entry{ ch, payload_off };
		r_summary.chunks.push_back(entry);
		r_summary.chunk_count++;
		r_summary.total_raw_bytes += ch.raw_size;
		r_summary.total_stored_bytes += ch.stored_size;

		switch (ch.tag) {
			case Tag::SHDR:
				r_summary.shader_chunks++;
				break;
			case Tag::PIPE:
				r_summary.pipeline_chunks++;
				break;
			case Tag::RSRC:
				r_summary.resource_chunks++;
				break;
			case Tag::RSPC:
				r_summary.sparse_chunks++;
				break;
			case Tag::USET:
				r_summary.uniform_set_chunks++;
				break;
			case Tag::CMDS:
				r_summary.cmd_chunks++;
				break;
			case Tag::PDIF:
				r_summary.pdif_chunks++;
				break;
			default:
				break;
		}

		// Eagerly decode lightweight metadata chunks for zero-GPU --info.
		if (ch.tag == Tag::HEAD || ch.tag == Tag::LAYT || ch.tag == Tag::PROF || ch.tag == Tag::PRES) {
			std::vector<uint8_t> bytes;
			if (read_chunk_payload(entry, bytes)) {
				const std::string text(reinterpret_cast<const char *>(bytes.data()), bytes.size());
				if (ch.tag == Tag::HEAD) {
					r_summary.head_text = text;
				} else if (ch.tag == Tag::LAYT) {
					r_summary.layout_fingerprint = text;
					r_summary.layout_matches = (text == compute_layout_fingerprint());
				} else if (ch.tag == Tag::PROF) {
					r_summary.prof_report = text;
				} else if (ch.tag == Tag::PRES) {
					r_summary.present_meta = text;
				}
			}
		}

		cursor = payload_off + ch.stored_size;
		if (ch.tag == Tag::END_) {
			break;
		}
	}

	r_summary.valid = true;
	return true;
}

FileSummary StreamReader::inspect_file(const std::string &p_path) {
	StreamReader reader;
	FileSummary summary;
	reader.open(p_path, summary);
	return summary;
}

} // namespace rd_capture
