/**************************************************************************/
/*  rd_capture_format.h                                                   */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Self-contained streaming binary container (.rdcap v1) for dual-frame   */
/* hardware profiling (Frame F) + deterministic RD capture (Frame F+1).   */
/**************************************************************************/

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace rd_capture {

static constexpr char kFileMagic[8] = { 'R', 'D', 'C', 'A', 'P', '\0', '\0', '\0' };
static constexpr uint32_t kFormatVersion = 1u;
static constexpr uint32_t kPageSize = 4096u;
static constexpr size_t kStreamRunBufBytes = 256u * 1024u; // 256 KiB bounded streaming buffer
static constexpr size_t kZlibOutBufBytes = 64u * 1024u; // 64 KiB zlib chunk output buffer

enum Codec : uint32_t {
	CODEC_RAW = 0u,
	CODEC_ZLIB = 2u,
};

// FourCC chunk tags (forward-compatible incremental tag design).
constexpr uint32_t make_fourcc(char a, char b, char c, char d) {
	return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) | (uint32_t(uint8_t(c)) << 16) | (uint32_t(uint8_t(d)) << 24);
}

struct Tag {
	static constexpr uint32_t HEAD = make_fourcc('H', 'E', 'A', 'D');
	static constexpr uint32_t LAYT = make_fourcc('L', 'A', 'Y', 'T');
	static constexpr uint32_t SHDR = make_fourcc('S', 'H', 'D', 'R');
	static constexpr uint32_t PIPE = make_fourcc('P', 'I', 'P', 'E');
	static constexpr uint32_t RSRC = make_fourcc('R', 'S', 'R', 'C');
	static constexpr uint32_t RSPC = make_fourcc('R', 'S', 'P', 'C');
	static constexpr uint32_t USET = make_fourcc('U', 'S', 'E', 'T');
	static constexpr uint32_t CMDS = make_fourcc('C', 'M', 'D', 'S');
	static constexpr uint32_t PDIF = make_fourcc('P', 'D', 'I', 'F');
	static constexpr uint32_t LPIX = make_fourcc('L', 'P', 'I', 'X');
	static constexpr uint32_t PHSH = make_fourcc('P', 'H', 'S', 'H');
	static constexpr uint32_t PROF = make_fourcc('P', 'R', 'O', 'F');
	static constexpr uint32_t PRES = make_fourcc('P', 'R', 'E', 'S');
	static constexpr uint32_t END_ = make_fourcc('E', 'N', 'D', ' ');
};

#pragma pack(push, 1)
struct FileHeader {
	char magic[8];
	uint32_t version;
	uint32_t pad;
};
static_assert(sizeof(FileHeader) == 16, "FileHeader must be 16 bytes");

struct ChunkHeader {
	uint32_t tag;
	uint32_t codec;
	uint64_t raw_size;
	uint64_t stored_size;
	uint32_t submit_index;
	uint32_t pad;
};
static_assert(sizeof(ChunkHeader) == 32, "ChunkHeader must be 32 bytes");
#pragma pack(pop)

// Logical resource handle relocation encoding (Zero Raw Host Pointers / RIDs).
// High 8 bits identify object kind; low 56 bits carry compact 1-based logical index.
enum LogicalKind : uint8_t {
	KIND_NONE = 0x00,
	KIND_BUFFER = 0xC1,
	KIND_TEXTURE = 0xC2,
	KIND_SAMPLER = 0xC3,
	KIND_SHADER = 0xC4,
	KIND_RENDER_PIPELINE = 0xC5,
	KIND_COMPUTE_PIPELINE = 0xC6,
	KIND_FRAMEBUFFER = 0xC7,
	KIND_UNIFORM_SET = 0xC8,
	KIND_VERTEX_ARRAY = 0xC9,
	KIND_INDEX_ARRAY = 0xCA,
};

constexpr uint64_t encode_logical_id(LogicalKind p_kind, uint32_t p_index) {
	return (uint64_t(p_kind) << 56) | uint64_t(p_index);
}
constexpr LogicalKind decode_logical_kind(uint64_t p_encoded) {
	return static_cast<LogicalKind>((p_encoded >> 56) & 0xFFu);
}
constexpr uint32_t decode_logical_index(uint64_t p_encoded) {
	return static_cast<uint32_t>(p_encoded & 0xFFFFFFFFull);
}

// 4-way unrolled 64-bit block hash with fused non-zero detection (saturates DRAM bandwidth).
uint64_t hash_block_nz(const uint8_t *p_data, size_t p_len, bool &r_nonzero);

// Canonical ABI layout fingerprint string for LAYT chunk validation.
std::string compute_layout_fingerprint();

// Hex-encoded SHA-256 of arbitrary byte buffer (uses Godot CryptoCore::sha256).
std::string sha256_hex(const uint8_t *p_data, size_t p_len);

// Sparse run record for zero-drift multi-iteration replay resets.
struct SparseRun {
	uint64_t offset = 0;
	std::vector<uint8_t> bytes;
};

struct ChunkIndexEntry {
	ChunkHeader header{};
	uint64_t payload_file_offset = 0;
};

struct FileSummary {
	bool valid = false;
	std::string error;
	uint32_t version = 0;
	uint64_t file_size = 0;
	std::string head_text;
	std::string layout_fingerprint;
	bool layout_matches = false;
	std::string prof_report;
	std::string present_meta;
	uint32_t chunk_count = 0;
	uint32_t shader_chunks = 0;
	uint32_t pipeline_chunks = 0;
	uint32_t resource_chunks = 0;
	uint32_t sparse_chunks = 0;
	uint32_t uniform_set_chunks = 0;
	uint32_t cmd_chunks = 0;
	uint32_t pdif_chunks = 0;
	uint64_t total_raw_bytes = 0;
	uint64_t total_stored_bytes = 0;
	std::vector<ChunkIndexEntry> chunks;
};

// Streaming writer with bounded RAM (< 512 KiB) and race-free abort + atomic rename.
class StreamWriter {
public:
	using AbortPredicate = std::function<bool()>;

	StreamWriter() = default;
	~StreamWriter();

	StreamWriter(const StreamWriter &) = delete;
	StreamWriter &operator=(const StreamWriter &) = delete;

	bool open(const std::string &p_final_path, AbortPredicate p_should_abort = nullptr);
	bool is_open() const { return fp_ != nullptr; }
	bool aborted() const { return aborted_; }
	const std::string &final_path() const { return final_path_; }
	const std::string &temp_path() const { return temp_path_; }

	// One-shot chunk helper (for small metadata / descriptor chunks).
	bool write_chunk(uint32_t p_tag, Codec p_codec, uint32_t p_submit_idx, const void *p_data, size_t p_len);

	// Streaming chunk API (for large buffers, textures, commands).
	bool begin_chunk(uint32_t p_tag, Codec p_codec, uint32_t p_submit_idx);
	bool write_chunk_bytes(const void *p_data, size_t p_len);
	bool end_chunk();

	// Streams a dense buffer/texture as sparse 4 KiB non-zero runs inside an RSPC chunk.
	// Prefix bytes (e.g. logical resource header) are written first, followed by {u64 off, u64 len, bytes}... + {0, 0}.
	bool write_sparse_resource_chunk(uint32_t p_tag, uint32_t p_submit_idx, const void *p_prefix, size_t p_prefix_len,
			const uint8_t *p_data, size_t p_len, std::vector<uint64_t> *r_page_hashes = nullptr);

	// Closes file, checks abort predicate BEFORE and AFTER atomic rename().
	// If aborted during rename(), unlinks final_path immediately.
	bool finish_and_commit();

	// Immediately closes and unlinks .tmp file.
	void abort_and_discard();

private:
	bool check_abort();
	bool flush_zlib(bool p_finish);

	std::FILE *fp_ = nullptr;
	std::string final_path_;
	std::string temp_path_;
	AbortPredicate should_abort_;
	bool aborted_ = false;
	bool in_chunk_ = false;
	uint64_t chunk_header_offset_ = 0;
	ChunkHeader active_header_{};
	void *zstream_ = nullptr; // z_stream* allocated lazily when codec == CODEC_ZLIB
	std::vector<uint8_t> zlib_out_buf_;
	std::vector<uint8_t> run_buf_;
};

// Zero-GPU fast reader & chunk decoder.
class StreamReader {
public:
	StreamReader() = default;
	~StreamReader();

	StreamReader(const StreamReader &) = delete;
	StreamReader &operator=(const StreamReader &) = delete;

	bool open(const std::string &p_path, FileSummary &r_summary);
	void close();
	bool is_open() const { return fp_ != nullptr; }

	bool read_chunk_payload(const ChunkIndexEntry &p_entry, std::vector<uint8_t> &r_out);

	// Convenience zero-GPU summary inspector (--info).
	static FileSummary inspect_file(const std::string &p_path);

private:
	std::FILE *fp_ = nullptr;
};

// Binary cursor helpers (little-endian deterministic serialization).
class ByteWriter {
public:
	void write_u8(uint8_t v) { buf_.push_back(v); }
	void write_u32(uint32_t v);
	void write_i32(int32_t v) { write_u32(static_cast<uint32_t>(v)); }
	void write_u64(uint64_t v);
	void write_f32(float v);
	void write_bytes(const void *p_data, size_t p_len);
	void write_string(const std::string &p_s);

	const uint8_t *data() const { return buf_.data(); }
	size_t size() const { return buf_.size(); }
	void clear() { buf_.clear(); }
	std::vector<uint8_t> &vec() { return buf_; }

private:
	std::vector<uint8_t> buf_;
};

class ByteReader {
public:
	ByteReader(const uint8_t *p_data, size_t p_size) : data_(p_data), size_(p_size) {}

	bool read_u8(uint8_t &r_v);
	bool read_u32(uint32_t &r_v);
	bool read_i32(int32_t &r_v) {
		uint32_t u = 0;
		if (!read_u32(u)) {
			return false;
		}
		r_v = static_cast<int32_t>(u);
		return true;
	}
	bool read_u64(uint64_t &r_v);
	bool read_f32(float &r_v);
	bool read_bytes(void *p_dst, size_t p_len);
	bool read_string(std::string &r_s);
	bool skip(size_t p_len);

	size_t offset() const { return pos_; }
	size_t remaining() const { return pos_ <= size_ ? (size_ - pos_) : 0; }
	const uint8_t *current_ptr() const { return data_ + pos_; }

private:
	const uint8_t *data_ = nullptr;
	size_t size_ = 0;
	size_t pos_ = 0;
};

} // namespace rd_capture
