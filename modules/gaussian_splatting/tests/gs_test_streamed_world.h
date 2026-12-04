#pragma once

#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_io.h"

#include "core/io/dir_access.h"
#include "core/io/resource_saver.h"
#include "core/os/os.h"

// One-route PR-11a-2: a test whose property is the chunk-streaming route takes a world that is on that route by its
// shape, not by an opt-out. A streamed (file-backed) world without an HLOD tree is case C2a of the one-route ADR (§12.7.2):
// it keeps the chunk route with route_policy = streaming (lod/hlod_auto_route.h) until CLN-RT07 (PR-13). A resident world
// without a tree (case C2b) gets an in-core tree at submission and takes the HLOD route instead.
//
// The world is the plain v3 file a generic ResourceSaver::save() writes, loaded as ResourceLoader loads it (a file-backed
// payload, as test_hlod_auto_route.cpp Tree::NONE). Static chunks survive the round trip. The destructor releases the world
// and removes the file; keep the fixture alive while a node or renderer still reads the world.
struct GsTestStreamedWorld {
	Ref<GaussianSplatWorld> world;
	String path;
	String failure; // Empty on success: the reason the world is not a streamed world without a tree.

	explicit GsTestStreamedWorld(const Ref<GaussianSplatWorld> &p_source) {
		if (p_source.is_null() || p_source->has_hlod_tree() || p_source->get_gaussian_data().is_null()) {
			failure = "the source must be a world with resident data and without an HLOD tree";
			return;
		}
		const uint32_t expected_count = p_source->get_gaussian_data()->get_count();
		path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_streamed_world_%d_%d.gsplatworld",
				int64_t(OS::get_singleton()->get_process_id()), int64_t(OS::get_singleton()->get_ticks_usec())));
		const Error saved = ResourceSaver::save(p_source, path);
		if (saved != OK) {
			failure = vformat("ResourceSaver::save() failed: %d", int(saved));
			return;
		}
		Error err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		world = loader.load(path, "", &err, false, nullptr, ResourceFormatLoader::CACHE_MODE_IGNORE);
		if (err != OK || world.is_null()) {
			failure = vformat("loading the saved world failed: %d", int(err));
			world.unref();
			return;
		}
		if (world->has_hlod_tree() || world->has_hlod_paged_source() || world->has_resident_gaussian_data()) {
			failure = "the loaded world is not a streamed (file-backed) world without an HLOD tree";
			world.unref();
			return;
		}
		const Ref<ChunkPayloadSource> source = world->get_chunk_payload_source();
		if (source.is_null() || !source->is_valid() || source->get_count() != expected_count) {
			failure = vformat("the loaded world has no valid file-backed payload source (source=%d valid=%d count=%d)",
					int(source.is_valid()), int(source.is_valid() && source->is_valid()), source.is_valid() ? int64_t(source->get_count()) : int64_t(-1));
			world.unref();
		}
	}
	~GsTestStreamedWorld() {
		world.unref();
		if (!path.is_empty()) {
			DirAccess::remove_absolute(path);
		}
	}
	GsTestStreamedWorld(const GsTestStreamedWorld &) = delete;
	GsTestStreamedWorld &operator=(const GsTestStreamedWorld &) = delete;
};
