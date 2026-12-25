#include "gs_world_rewrite.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_hlod_auto_tree.h"
#include "../core/gaussian_splat_world.h"
#include "../core/streaming_chunk_payload_source.h"
#include "gaussian_splat_world_paged.h"
#include "gs_world_writer.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/os/mutex.h"
#include "core/os/os.h"

#include <cstring>

namespace gs_world_rewrite {

namespace {

constexpr uint32_t RUN_SPLATS = 4096u;
constexpr uint32_t TILE_SPLATS = 65536u; // the size of a tile does not change the tree, only memory and reads
constexpr int REPORTED_DROPPED = 8;
constexpr int64_t ISLAND_FIELD = 4; // in the "fields" of a world's PLY side data

#ifdef TESTS_ENABLED
int64_t free_disk_bytes_for_test = -1;
int *builds_on_full_disk = nullptr;
void (*scan_done_hook)() = nullptr;
uint32_t max_dropped_in_a_row = MAX_DROPPED_IN_A_ROW;
#else
constexpr uint32_t max_dropped_in_a_row = MAX_DROPPED_IN_A_ROW;
#endif

// Reads a world of any kind in blocks: its leaves for a paged package, runs of splats otherwise. The splats are the ones the
// renderer gets.
class SplatBlocks {
	Ref<ChunkPayloadSource> streamed;
	Ref<GaussianData> resident;
	Ref<GaussianSplatHlodPagedSource> paged;
	LocalVector<uint32_t> leaves; // of a paged package, in payload order
	uint32_t splats = 0, high = 0;

public:
	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> sh;

	explicit SplatBlocks(const GaussianSplatWorld &p_world) :
			streamed(p_world.get_chunk_payload_source()), resident(p_world.get_gaussian_data()), paged(p_world.get_hlod_paged_source()),
			splats(p_world.get_splat_count()), high(p_world.get_sh_high_order_count()) {
		if (resident.is_valid()) {
			// Its splats were loaded from the file, and may have been edited since.
			streamed.unref();
			paged.unref();
		}
		if (paged.is_valid()) {
			const Vector<GaussianSplatHlodPagedSource::NodeRecord> &nodes = paged->get_nodes();
			for (int64_t i = 0; i < nodes.size(); ++i) {
				if (nodes[i].is_leaf) {
					leaves.push_back(uint32_t(i));
				}
			}
		}
	}
	uint32_t count() const { return paged.is_valid() ? leaves.size() : (splats + RUN_SPLATS - 1u) / RUN_SPLATS; }

	// Fills gaussians and sh; r_first is the index of the first one in the world.
	bool read(uint32_t p_block, uint32_t &r_first) {
		if (paged.is_valid()) {
			Vector<Gaussian> node;
			Vector<Vector3> node_sh;
			String reason;
			if (paged->read_node_payload(leaves[p_block], node, node_sh, reason) != OK) {
				return false;
			}
			gaussians.resize(node.size());
			sh.resize(node_sh.size());
			for (int64_t i = 0; i < node.size(); ++i) {
				gaussians[i] = node[i];
			}
			for (int64_t i = 0; i < node_sh.size(); ++i) {
				sh[i] = node_sh[i];
			}
			r_first = uint32_t(paged->get_nodes()[leaves[p_block]].topology.payload_first);
		} else {
			r_first = p_block * RUN_SPLATS;
			const uint32_t wanted = MIN(RUN_SPLATS, splats - r_first);
			uint32_t first_order = 0, high_order = 0;
			const bool ok = streamed.is_valid() ? streamed->capture_chunk_snapshot(r_first, wanted, gaussians, sh, first_order, high_order)
					: resident.is_valid()       ? resident->capture_chunk_snapshot(r_first, wanted, gaussians, sh, first_order, high_order)
												: false;
			if (!ok || high_order != high || gaussians.size() != wanted) {
				return false;
			}
		}
		return uint64_t(sh.size()) == uint64_t(gaussians.size()) * high;
	}
	Vector3 *sh_of(uint32_t p_index) { return high > 0u ? sh.ptr() + uint64_t(p_index) * high : nullptr; }
};

enum class SplatState { FINITE, REPAIRED, BROKEN };

// Broken is what the renderer draws as nothing (gaussian_render_fields_finite() and the SH check in pack_gaussian()). The other
// fields that a tree builder checks (finite_gaussian() in core/gaussian_splat_hlod_tiled_bake.cpp) are visible in no such way: the
// renderer takes zero for them, and so does this.
SplatState check_splat(Gaussian &r_g, const Vector3 *p_sh_high, uint32_t p_high) {
	// The bits, because the module is compiled with -ffast-math on some platforms, which may fold std::isfinite() away.
	const auto finite = [](const float *p_values, uint32_t p_count) {
		for (uint32_t i = 0; i < p_count; ++i) {
			uint32_t bits;
			memcpy(&bits, p_values + i, sizeof(bits));
			if ((bits & 0x7f800000u) == 0x7f800000u) {
				return false;
			}
		}
		return true;
	};
	static_assert(sizeof(Vector3) == 3 * sizeof(float) && sizeof(Quaternion) == 4 * sizeof(float) && sizeof(Color) == 4 * sizeof(float));
	if (!finite(&r_g.position.x, 3) || !finite(&r_g.scale.x, 3) || !finite(&r_g.rotation.x, 4) || !finite(&r_g.opacity, 1) ||
			!finite(&r_g.sh_dc.r, 4) || !finite(&r_g.sh_1[0].x, 9) || (p_high > 0u && !finite(&p_sh_high[0].x, p_high * 3u))) {
		return SplatState::BROKEN;
	}
	SplatState state = SplatState::FINITE;
	for (float *value : { &r_g.normal.x, &r_g.normal.y, &r_g.normal.z, &r_g.area, &r_g.stroke_age, &r_g.brush_axes.x, &r_g.brush_axes.y }) {
		if (!finite(value, 1)) {
			*value = 0.0f; // each by itself: the rest of a normal stays, as in the renderer
			state = SplatState::REPAIRED;
		}
	}
	return state;
}

// The PLY side data lists one value per splat, in the order of the file.
Dictionary without_dropped_side_data(const Dictionary &p_metadata, uint32_t p_splats, const LocalVector<uint32_t> &p_dropped) {
	if (p_dropped.is_empty() || p_metadata.get("gs_ply_semantics", Variant()).get_type() != Variant::DICTIONARY) {
		return p_metadata;
	}
	Dictionary metadata = p_metadata.duplicate();
	Dictionary side = Dictionary(p_metadata["gs_ply_semantics"]).duplicate();
	for (const Variant &key : side.keys()) {
		if (!side[key].is_array()) {
			continue;
		}
		const Array values = side[key];
		if (uint32_t(values.size()) != p_splats) {
			continue;
		}
		Array kept;
		uint32_t next = 0;
		for (uint32_t i = 0; i < p_splats; ++i) {
			if (next < p_dropped.size() && p_dropped[next] == i) {
				++next;
			} else {
				kept.push_back(values[i]);
			}
		}
		side[key] = kept;
	}
	metadata["gs_ply_semantics"] = side;
	return metadata;
}

void erase(const String &p_path) {
	if (!DirAccess::dir_exists_absolute(p_path)) {
		return;
	}
	{
		Ref<DirAccess> dir = DirAccess::open(p_path);
		if (dir.is_valid()) {
			dir->erase_contents_recursive();
		}
	}
	DirAccess::remove_absolute(p_path);
}

// The builder runs one job per process; imports run on several editor threads. Held only around build(), which runs on its
// own threads: waiting for the WorkerThreadPool under it could start another import on this thread and deadlock.
BinaryMutex build_mutex;

} // namespace

String StagingDir::path_for(const String &p_dest_file) {
	const String native = ProjectSettings::get_singleton()->globalize_path(p_dest_file).simplify_path();
	return native.get_base_dir().path_join(".gsv4_" + native.get_file().md5_text().substr(0, 16));
}

Error StagingDir::create(const String &p_dest_file) {
	const String candidate = path_for(p_dest_file);
	erase(candidate);
	const Error err = DirAccess::make_dir_absolute(candidate);
	if (err == OK) {
		path = candidate;
	}
	return err;
}

StagingDir::~StagingDir() {
	if (path.is_empty()) {
		return;
	}
	erase(path);
	if (DirAccess::dir_exists_absolute(path)) {
		WARN_PRINT(vformat("The temporary directory %s of a GaussianSplatWorld build could not be removed; the next build of the same file will.", path));
	}
}

String Report::dropped_text() const {
	String text;
	for (int64_t index : first_dropped) {
		text += (text.is_empty() ? "" : ", ") + itos(index);
	}
	return dropped > uint32_t(first_dropped.size()) ? text + " and more" : text;
}

uint32_t max_dropped(uint32_t p_splats) {
	return MAX(16u, p_splats / 1000u);
}

Error write_plain(const Ref<GaussianSplatWorld> &p_world, const String &p_file, const Options &p_options, Report &r_report, String &r_reason) {
	SplatBlocks blocks(**p_world);
	const uint32_t splats = p_world->get_splat_count(), high = p_world->get_sh_high_order_count();
	r_report = Report();
	r_report.splats = splats;
	LocalVector<uint32_t> dropped;
	AABB bounds;
	uint64_t kept = 0;
	uint32_t in_a_row = 0, longest = 0;
	struct Digest {
		uint8_t bytes[32] = {};
	};
	LocalVector<Digest> digests; // of every block, as it was read first
	// Reads one block; what is left in blocks.gaussians afterwards is what the file gets.
	const auto prepare = [&](uint32_t p_block, bool p_count) {
		uint32_t first = 0, written = 0;
		if (!blocks.read(p_block, first)) {
			r_reason = "paged_v4_source_read_failed";
			return ERR_FILE_CANT_READ;
		}
		Digest digest;
		CryptoCore::SHA256Context hash;
		hash.start();
		hash.update(reinterpret_cast<const uint8_t *>(blocks.gaussians.ptr()), size_t(blocks.gaussians.size()) * sizeof(Gaussian));
		if (high > 0u) {
			hash.update(reinterpret_cast<const uint8_t *>(blocks.sh.ptr()), size_t(blocks.sh.size()) * sizeof(Vector3));
		}
		hash.finish(digest.bytes);
		if (p_count) {
			digests.push_back(digest);
		} else if (memcmp(digest.bytes, digests[p_block].bytes, sizeof(digest.bytes)) != 0) {
			r_reason = "paged_v4_source_changed";
			return ERR_BUSY;
		}
		for (uint32_t i = 0; i < blocks.gaussians.size(); ++i) {
			const SplatState state = check_splat(blocks.gaussians[i], blocks.sh_of(i), high);
			if (p_count) {
				r_report.repaired += state == SplatState::REPAIRED ? 1u : 0u;
				in_a_row = state == SplatState::BROKEN ? in_a_row + 1u : 0u;
				longest = MAX(longest, in_a_row);
			}
			if (state == SplatState::BROKEN) {
				if (p_count) {
					++r_report.dropped;
					if (r_report.first_dropped.size() < REPORTED_DROPPED) {
						r_report.first_dropped.push_back(int64_t(first) + i);
					}
					if (r_report.dropped <= max_dropped(splats)) {
						dropped.push_back(first + i);
					}
				}
				continue;
			}
			if (written != i) {
				blocks.gaussians[written] = blocks.gaussians[i];
				for (uint32_t c = 0; c < high; ++c) {
					blocks.sh_of(written)[c] = blocks.sh_of(i)[c];
				}
			}
			if (p_options.transform && !p_options.transform(blocks.gaussians[written], blocks.sh_of(written))) {
				return ERR_INVALID_DATA;
			}
			++written;
		}
		blocks.gaussians.resize(written);
		return OK;
	};
	for (uint32_t block = 0; block < blocks.count(); ++block) {
		const Error err = prepare(block, true);
		if (err != OK) {
			return err;
		}
		for (const Gaussian &g : blocks.gaussians) {
			if (kept++ == 0u) {
				bounds = AABB(g.position, Vector3());
			} else {
				bounds.expand_to(g.position);
			}
		}
	}
	if (r_report.dropped > max_dropped(splats) || longest > max_dropped_in_a_row || kept == 0u) {
		r_reason = vformat("paged_v4_too_many_splats_not_finite: %d of %d", r_report.dropped, splats) +
				(longest > max_dropped_in_a_row ? vformat(", %d in a row", longest) : String());
		return ERR_FILE_CORRUPT;
	}
	if (p_options.only_if_changed && r_report.dropped == 0u && r_report.repaired == 0u) {
		return ERR_SKIP;
	}
#ifdef TESTS_ENABLED
	if (scan_done_hook) {
		scan_done_hook();
	}
#endif
	{
		// All of these exist at the same time. The builder checks its own needs again before it writes.
		const uint64_t splat_bytes = sizeof(Gaussian) + uint64_t(high) * sizeof(Vector3);
		const uint64_t sorted_copy = p_options.in_spatial_order ? 0u : kept * (splat_bytes + sizeof(uint32_t));
		const uint64_t needed = kept * splat_bytes + exact_package_bytes(kept, splat_bytes) + sorted_copy + gs_world_writer::kDefaultFreeDiskMargin;
		const Ref<DirAccess> dir = DirAccess::open(p_file.get_base_dir());
		uint64_t free_bytes = dir.is_valid() ? dir->get_space_left() : 0u;
#ifdef TESTS_ENABLED
		if (free_disk_bytes_for_test >= 0) {
			free_bytes = uint64_t(free_disk_bytes_for_test);
		}
#endif
		if (needed > free_bytes) {
			r_reason = vformat("paged_v4_rewrite_disk: needs %d MiB, %d MiB free", int64_t(needed >> 20) + 1, int64_t(free_bytes >> 20));
			return ERR_FILE_CANT_WRITE;
		}
	}
	gs_world_writer::PlainSpec spec;
	spec.splat_count = uint32_t(kept);
	spec.sh_degree = p_world->get_sh_degree();
	spec.sh_first_order = p_world->get_sh_first_order_count();
	spec.sh_high_order = high;
	spec.is_2d = p_world->get_2d_mode();
	spec.bounds = bounds;
	spec.chunk_count = blocks.count();
	spec.metadata = without_dropped_side_data(p_options.metadata, splats, dropped);
	gs_world_writer::Writer writer;
	Error err = writer.begin_plain(p_file, spec, gs_world_writer::CodecParams(), gs_world_writer::SourceMode::REITERABLE,
			gs_world_writer::Limits::unbounded());
	while (err == OK && writer.current_pass() != gs_world_writer::Writer::kNoPass) {
		for (uint32_t block = 0; block < blocks.count() && err == OK; ++block) {
			const Error read_error = prepare(block, false);
			if (read_error != OK) {
				return read_error;
			}
			gs_world_writer::ChunkDesc chunk;
			chunk.bounds = bounds;
			err = writer.append_chunk(chunk, blocks.gaussians.ptr(), blocks.sh_of(0), blocks.gaussians.size());
		}
	}
	if (err == OK) {
		err = writer.finalize();
	}
	if (err != OK) {
		r_reason = "paged_v4_rewrite_failed: " + writer.get_report().reason;
	}
	return err;
}

Dictionary build_limits(uint64_t p_splats, uint64_t p_splat_bytes) {
	const uint64_t base = uint64_t(1) << 30;
	Dictionary limits;
	limits["max_ram_bytes"] = int64_t(MAX_RAM_BYTES);
	limits["max_scratch_bytes"] = int64_t(base + p_splats * (4u * p_splat_bytes + 512u));
	limits["max_output_bytes"] = int64_t(base + p_splats * (2u * p_splat_bytes + 512u));
	limits["deadline_sec"] = int64_t(1800u + p_splats / 2500u);
	return limits;
}

uint64_t exact_package_bytes(uint64_t p_splats, uint64_t p_splat_bytes) {
	return p_splats * p_splat_bytes / 3u * 4u;
}

Error build_package(const String &p_source, const String &p_package, const PackageOptions &p_options, const String &p_fingerprint,
		const Dictionary &p_limits, PackageReport &r_report, String &r_reason) {
#ifdef TESTS_ENABLED
	if (builds_on_full_disk != nullptr) {
		++*builds_on_full_disk;
		r_reason = "preflight_disk"; // as the package writer reports it
		return ERR_FILE_CANT_WRITE;
	}
#endif
	Dictionary options;
	options["scratch_dir"] = p_package.get_base_dir();
	options["codec"] = p_options.gsq ? "gsq" : "none";
	if (p_options.gsq && !p_options.codec_params.is_empty()) {
		options["codec_params"] = p_options.codec_params;
	}
	if (p_options.ignore_island_marks) {
		options["ignore_island_marks"] = true;
	}
	options["max_tile_splats"] = int64_t(TILE_SPLATS);
	options["worker_count"] = int64_t(CLAMP(OS::get_singleton()->get_processor_count() - 1, 1, 4));
	options["source_fingerprint"] = p_fingerprint;
	options["limits"] = p_limits;
	Dictionary report;
	{
		MutexLock lock(build_mutex);
		report = GaussianSplatHlodAutoTree::build(p_source, p_package, options);
	}
	r_reason = report.get("reason", "");
	r_report.tree_sha = report.get("tree_sha", "");
	r_report.ignored_island_splats = uint32_t(int64_t(report.get("ignored_island_splats", 0)));
	return Error(int(report.get("error", FAILED)));
}

bool has_island_ids(const Dictionary &p_metadata) {
	const Variant side = p_metadata.get("gs_ply_semantics", Variant());
	return side.get_type() == Variant::DICTIONARY && (int64_t(Dictionary(side).get("fields", 0)) & ISLAND_FIELD) != 0;
}

static uint32_t count_island_marks(const Dictionary &p_metadata) {
	if (!has_island_ids(p_metadata)) {
		return 0u;
	}
	uint32_t marked = 0;
	const Array ids = Dictionary(p_metadata["gs_ply_semantics"]).get("island_ids", Array());
	for (const Variant &id : ids) {
		marked += int64_t(id) != 0 ? 1u : 0u;
	}
	return marked;
}

bool has_island_marks(const Dictionary &p_metadata) {
	return count_island_marks(p_metadata) > 0u;
}

uint32_t remove_island_marks(Dictionary &r_metadata) {
	if (!has_island_ids(r_metadata)) {
		return 0u;
	}
	const uint32_t marked = count_island_marks(r_metadata);
	Dictionary metadata = r_metadata.duplicate();
	Dictionary side = Dictionary(metadata["gs_ply_semantics"]).duplicate();
	const int64_t fields = int64_t(side["fields"]) & ~ISLAND_FIELD;
	side["fields"] = fields;
	side.erase("island_ids");
	if (fields != 0) { // regions and wind are in the splats; the builder reads that they are
		metadata["gs_ply_semantics"] = side;
	} else {
		metadata.erase("gs_ply_semantics");
	}
	r_metadata = metadata;
	return marked;
}

#ifdef TESTS_ENABLED
void set_free_disk_bytes_for_test(int64_t p_bytes) {
	free_disk_bytes_for_test = p_bytes;
}

void set_disk_full_for_test(int *r_builds) {
	builds_on_full_disk = r_builds;
}

void set_scan_done_hook_for_test(void (*p_hook)()) {
	scan_done_hook = p_hook;
}

void set_max_dropped_in_a_row_for_test(int64_t p_splats) {
	max_dropped_in_a_row = p_splats < 0 ? MAX_DROPPED_IN_A_ROW : uint32_t(p_splats);
}
#endif

} // namespace gs_world_rewrite
