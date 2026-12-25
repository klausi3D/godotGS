#pragma once

#include "core/math/aabb.h"
#include "core/object/ref_counted.h"
#include "core/string/ustring.h"
#include "core/variant/dictionary.h"
#include "core/variant/variant.h"

#include <functional>

class GaussianSplatWorld;
struct Gaussian;

// Writes the splats of any world again as a plain uncompressed v3 file, block by block, and builds a paged V4 package from such
// a file with the out-of-core builder. The world importer uses it for sources that no builder takes as they are, and the
// transform bake (core/gs_world_transform_bake.h) for worlds that are too large to be baked in memory.
namespace gs_world_rewrite {

// A private directory next to p_dest_file, deleted with everything in it on every exit. The name depends only on the
// destination: parallel jobs never share it, and the next job for the same file removes what a crash left behind. It is short
// because the builder's native renames are subject to the Windows path limit.
struct StagingDir {
	String path;

	static String path_for(const String &p_dest_file);
	Error create(const String &p_dest_file);
	StagingDir() = default;
	~StagingDir();
	StagingDir(const StagingDir &) = delete;
	StagingDir &operator=(const StagingDir &) = delete;
};

struct Options {
	// Applied to every splat that is kept, with its high-order SH (null without any). False stops the job; r_reason is the
	// caller's then. Called once per pass and splat, so it must always give the same result.
	std::function<bool(Gaussian &, Vector3 *)> transform;
	Dictionary metadata;
	bool only_if_changed = false; // ERR_SKIP when every value of every splat is finite
	bool in_spatial_order = false; // a world with a tree is; the builder then needs no disk for a sorted copy
};

struct Report {
	uint32_t splats = 0; // of the world
	uint32_t repaired = 0; // a field that draws nothing by itself was not finite and got the value the renderer takes for it
	uint32_t dropped = 0; // not finite, left out
	PackedInt64Array first_dropped; // the first of them, as indices in the world's splat order
	String dropped_text() const; // "7, 907, 1807 and more"
};

// Peak memory: one block of splats (at most 16384); a world in memory stays there. The world is read three times, and every block
// has to be the same each time (ERR_BUSY, "paged_v4_source_changed"). Checks first that the disk has room for the file, for the
// package built from it and for the builder's sorted copy. Too many splats that are not finite are an error (max_dropped()).
Error write_plain(const Ref<GaussianSplatWorld> &p_world, const String &p_file, const Options &p_options, Report &r_report, String &r_reason);

// Training and conversion leave single splats that are not finite; they draw nothing, so leaving them out changes nothing. Damage
// to a file hits whole blocks: one lost run of 4096 splats is one in 250 of a world of a million. One in 1000 lies between
// the two. A world of a few hundred splats may have a handful whatever its size, so up to 16 are always accepted.
uint32_t max_dropped(uint32_t p_splats);
// In a world of many millions one lost block stays under that share, so its length counts as well: a quarter of a block in a row
// is damage. Below 1,024,000 splats the share is the tighter limit.
constexpr uint32_t MAX_DROPPED_IN_A_ROW = 1024u;

// Limits of one out-of-core build. They follow from the source alone, never from this machine, because the import metadata
// states them and the .import file is usually under version control.
// - RAM: 4 GiB reserved at most. The builder admits fewer workers before it refuses, and what it really uses is far less.
// - Scratch and output: upper bounds of what the builder can write for this many splats, so they stop a runaway build and
//   not a legitimate one. Scratch: a sorted copy (one record and an index per splat) plus every leaf, interior and
//   frontier payload once on disk (order_pass_rest_bound). Output: leaves, interiors, page padding, sidecar. What really
//   limits a build is the free disk space: the builder checks it before every write and keeps 64 MiB free.
// - Deadline: an editor import cannot be cancelled, so a build that hangs must end by itself. Half an hour plus 400 us per
//   splat is over ten times the measured time.
constexpr uint64_t MAX_RAM_BYTES = uint64_t(4) << 30;
Dictionary build_limits(uint64_t p_splats, uint64_t p_splat_bytes);

// Upper estimate of an exact package: every splat, and a third more in the interior nodes, which is the bound the builder
// reserves (order_pass_rest_bound). Measured with 70,000 splats: a tenth more.
uint64_t exact_package_bytes(uint64_t p_splats, uint64_t p_splat_bytes);

// Of GaussianSplatHlodAutoTree::build(). The default is an exact package.
struct PackageOptions {
	bool gsq = false;
	Dictionary codec_params; // with gsq: what differs from the default ones
	bool ignore_island_marks = false; // marked splats stay in the world, without the marks
};

struct PackageReport {
	String tree_sha;
	uint32_t ignored_island_splats = 0;
};

// Builds p_package from the plain v3 file p_source; the scratch files go into the directory of p_package. Waits for another such
// build in this process. Peak memory: the builder's reservation, at most MAX_RAM_BYTES, whatever the size of the world.
Error build_package(const String &p_source, const String &p_package, const PackageOptions &p_options, const String &p_fingerprint,
		const Dictionary &p_limits, PackageReport &r_report, String &r_reason);

// Island ids in a world's PLY side data make the builder cut those splats out into separate world files.
bool has_island_marks(const Dictionary &p_metadata);
// Whether there is a column of ids, even if all of them are 0, which marks nothing.
bool has_island_ids(const Dictionary &p_metadata);
// Takes the column out, so the builder keeps the splats in the world. Returns how many splats were marked.
uint32_t remove_island_marks(Dictionary &r_metadata);

#ifdef TESTS_ENABLED
// The free disk space that write_plain() sees. A negative value asks the drive.
void set_free_disk_bytes_for_test(int64_t p_bytes);
// While this is not null, build_package() fails as on a full disk, and counts how often. The package writer has no seam for that.
void set_disk_full_for_test(int *r_builds);
// Called after the first pass over the world. Null: none.
void set_scan_done_hook_for_test(void (*p_hook)());
// Replaces MAX_DROPPED_IN_A_ROW, for a world that is too small to reach it. A negative value restores it.
void set_max_dropped_in_a_row_for_test(int64_t p_splats);
#endif

} // namespace gs_world_rewrite
