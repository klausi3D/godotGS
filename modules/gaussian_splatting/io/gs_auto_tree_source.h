#pragma once

#include "../core/gaussian_splat_hlod_tiled_bake.h"
#include "../core/streaming_chunk_payload_source.h"
#include "gsq/gsq_codec.h"

#include "core/os/mutex.h"

#include <memory>

// What the D2 driver needs from an input world besides the TiledBakeSource data
// contract. One implementation per input format; open_auto_tree_source() picks it.
class AutoTreeSource : public gs_hlod::TiledBakeSource {
public:
	struct Stats {
		// A page is one TiledBakeSource chunk: a GSQ page, or a run of a raw v3 world.
		uint64_t page_count = 0;
		uint64_t pages_decoded = 0;
		uint64_t pages_decoded_digest_checked = 0;
		uint64_t failures = 0;
		String last_reason;
	};

	gs_hlod::TiledBakeSourceInfo get_info() const override { return info; }
	Stats get_stats() const;
	uint32_t get_sh_degree() const { return sh_degree; }
	bool is_2d() const { return mode_2d; }
	AABB get_bounds() const { return bounds; }
	Dictionary get_metadata() const { return metadata; }
	// Conservative retained directory/path estimate, excluding caller-owned output.
	uint64_t get_reserved_bytes() const { return reserved_bytes; }
	// Admitted transient reservation during open().
	uint64_t get_open_peak_reserved_bytes() const { return open_peak_reserved_bytes; }
	// Per concurrent read: private scratch, excluding the returned chunk.
	uint64_t get_decode_scratch_bytes() const { return decode_scratch_bytes; }
	// Adds report fields that exist only for this input format.
	// A new kind of input may be refused when the order pass has no disk. One that could be
	// baked before the pass existed falls back to reading the source per tile.
	virtual bool requires_order_pass() const { return false; }
	virtual void add_report_fields(Dictionary &r_report) const {}

protected:
	String file_path;
	uint64_t file_bytes = 0;
	gs_hlod::TiledBakeSourceInfo info;
	uint32_t sh_degree = 0;
	bool mode_2d = false;
	AABB bounds;
	Dictionary metadata;
	uint64_t reserved_bytes = 0;
	uint64_t open_peak_reserved_bytes = 0;
	uint64_t decode_scratch_bytes = 0;
	// The sole lock for every shared counter and reason; reads are per-call, and
	// immutable directory state needs no lock after open.
	mutable BinaryMutex stats_mutex;
	mutable Stats stats;

	void reset_common(String *r_error);
	Error fail(Error p_error, const String &p_reason, String *r_error) const;
};

// D2-3: plain v3 + bit 7 GSQ input only; validate header/directory at open,
// then reuse the GSQ decoder with stored AND decoded digest verification always
// enabled. No public switch may disable either check. Descriptors partition
// [0, splat_count); each read owns its buffers in ascending global input order.
// After open, concurrent descriptor/read/stat calls must be safe. Decoder state
// must be per-call or leased; shared counters/reasons must use one documented lock.
class GsqAutoTreeSource : public AutoTreeSource {
public:
	// Configure before publication; open must not race any other method. All
	// successful-open state is immutable thereafter except stats, guarded below.
	Error open(const String &p_path, String *r_error = nullptr, uint64_t p_max_ram_bytes = UINT64_MAX);
	Error get_chunk_info(uint32_t p_chunk, gs_hlod::TiledBakeChunkInfo &r_info, String *r_error = nullptr) const override;
	Error read_chunk(uint32_t p_chunk, gs_hlod::TiledBakeChunk &r_chunk, String *r_error = nullptr) const override;

private:
	struct Page {
		uint64_t offset = 0;
		uint32_t stored_bytes = 0;
		uint8_t stored_digest[gs_gsq::kDigestBytes] = {};
		uint8_t decoded_digest[gs_gsq::kDigestBytes] = {};
		uint32_t extent[6] = {};
		gs_hlod::TiledBakeChunkInfo chunk;
	};
	LocalVector<Page> pages;
	gs_gsq::EncodeParams codec_params;
};

// Uncompressed plain v3 input (2.2a): raw Gaussian and high-order SH sections read
// on demand through StagedFileChunkPayloadSource, never as a whole.
//
// - A chunk is a run of at most kRunSplats consecutive splats in FILE order, so the
//   global index of a splat is its index in the file, as in a resident load.
// - The format stores neither digests nor per-run bounds, so open() reads the payload
//   once, one run at a time, and keeps per run its tight centre bounds and the SHA-256
//   of its data. Every later read is checked against that digest: a file that changes
//   while the bake reads it fails with v3_input_changed, never with a mixed tree.
// - Per-splat chunk index lists are range-checked but never loaded. They do not shape
//   the tree: like a resident bake, it covers every splat of the payload.
// - Retained memory grows per run (not per splat); one read owns one run.
//
// The same threading contract as GsqAutoTreeSource applies.
class RawV3AutoTreeSource : public AutoTreeSource {
public:
	// The generators' and the GSQ writer's usual chunk size: small enough that a tile
	// reads little beyond its own splats when the file is spatially ordered.
	static constexpr uint32_t kRunSplats = 4096u;

	RawV3AutoTreeSource();
	~RawV3AutoTreeSource() override;
	// p_deadline_usec: absolute OS ticks, checked per run while open() reads the world.
	Error open(const String &p_path, String *r_error = nullptr, uint64_t p_max_ram_bytes = UINT64_MAX,
			uint64_t p_deadline_usec = UINT64_MAX);
	Error get_chunk_info(uint32_t p_chunk, gs_hlod::TiledBakeChunkInfo &r_info, String *r_error = nullptr) const override;
	Error read_chunk(uint32_t p_chunk, gs_hlod::TiledBakeChunk &r_chunk, String *r_error = nullptr) const override;
	void add_report_fields(Dictionary &r_report) const override;
	bool requires_order_pass() const override { return true; }
	uint64_t get_payload_bytes() const { return payload_bytes; }
	// Payload bytes read from the file so far, including the pass in open().
	uint64_t get_bytes_read() const;

private:
	struct Run {
		gs_hlod::TiledBakeChunkInfo chunk;
		uint8_t digest[32] = {};
	};
	LocalVector<Run> runs;
	Ref<StagedFileChunkPayloadSource> payload;
	uint64_t payload_bytes = 0;
	uint64_t gaussian_offset = 0;
	uint32_t layout_version = 0;
	Error read_run(uint32_t p_first, uint32_t p_count, gs_hlod::TiledBakeChunk &r_chunk, uint8_t r_digest[32], String &r_reason) const;
};

// Opens p_path with the source its header asks for. Returns null with r_result and
// r_error set when the world cannot be a D2 input:
//   ERR_UNAVAILABLE   input_v1_unsupported, input_v2_prototype_unsupported,
//                     input_already_has_tree, input_compressed_unsupported,
//                     input_version_unsupported, input_flags_unsupported
//   ERR_FILE_UNRECOGNIZED  input_not_gsplatworld
//   ERR_FILE_CORRUPT  input_truncated_header, or the opened source's own gsq_*/v3_* reason
// The source is returned even when its open() fails, so the caller can report the
// memory it admitted.
std::unique_ptr<AutoTreeSource> open_auto_tree_source(const String &p_path, Error &r_result, String *r_error,
		uint64_t p_max_ram_bytes, uint64_t p_deadline_usec);
