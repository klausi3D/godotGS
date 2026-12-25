#include "hlod_world_route_check.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_world.h"
#include "hlod_resident_auto_tree.h"

#include "core/io/file_access.h"
#include "core/io/resource_importer.h"
#include "core/os/mutex.h"
#include "core/templates/hash_set.h"

namespace gs_hlod_world_route_check {

static const char *const IMPORT_FAILURE_KEY = "gs_import_failure";

ImportFailure import_failure(const GaussianSplatWorld &p_world) {
	ImportFailure failure;
	if (p_world.get_splat_count() != 0u || p_world.has_hlod_paged_source()) {
		return failure;
	}
	const Variant stored = p_world.get_metadata().get(IMPORT_FAILURE_KEY, Variant());
	if (stored.get_type() != Variant::DICTIONARY) {
		return failure;
	}
	const Dictionary entry = stored;
	failure.failed = true;
	failure.source = entry.get("source", "");
	failure.reason = entry.get("reason", "");
	failure.remedy = entry.get("remedy", "");
	failure.error = entry.get("error", 0);
	failure.temporary = entry.get("temporary", false);
	return failure;
}

Ref<GaussianSplatWorld> make_failed_import(const ImportFailure &p_failure) {
	Dictionary entry;
	entry["source"] = p_failure.source;
	entry["reason"] = p_failure.reason;
	entry["remedy"] = p_failure.remedy;
	entry["error"] = p_failure.error;
	entry["temporary"] = p_failure.temporary;
	Dictionary metadata;
	metadata[IMPORT_FAILURE_KEY] = entry;
	Ref<GaussianData> no_splats;
	no_splats.instantiate();
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(no_splats);
	world->set_metadata(metadata);
	return world;
}

Problem find(const GaussianSplatWorld &p_world) {
	if (import_failure(p_world).failed) {
		return Problem::IMPORT_FAILED;
	}
	if (p_world.has_hlod_paged_source() || p_world.get_splat_count() == 0u) {
		return Problem::NONE;
	}
	if (!p_world.has_resident_gaussian_data()) {
		return p_world.has_hlod_tree() ? Problem::FILE_BACKED_TREE : Problem::FILE_BACKED_NO_TREE;
	}
	const Ref<GaussianData> data = p_world.get_gaussian_data();
	if (data.is_null()) {
		return Problem::NONE;
	}
	if (data->get_animation_state_machine().is_valid()) {
		return Problem::ANIMATED_PAYLOAD;
	}
	if (p_world.has_hlod_tree()) {
		return Problem::NONE;
	}
	if (data->has_meta("gs_ply_semantics")) {
		return Problem::SEMANTIC_NO_TREE;
	}
	return uint64_t(data->get_count()) > gs_hlod_resident_auto_tree::effective_budget().max_splats ? Problem::LARGE_NO_TREE : Problem::NONE;
}

ImportNote import_note(const GaussianSplatWorld &p_world) {
	ImportNote note;
	note.failure = import_failure(p_world);
	note.copy = note.failure.failed && p_world.is_built_in();
	const String path = p_world.get_path();
	const ResourceFormatImporter *importer = ResourceFormatImporter::get_singleton();
	if (!importer || path.is_empty() || !FileAccess::exists(path + ".import")) {
		return note;
	}
	note.imported = true;
	const Variant metadata = importer->get_resource_metadata(path);
	note.refusal = metadata.get_type() == Variant::DICTIONARY ? String(Dictionary(metadata).get("paged_v4_refusal", "")) : String();
	return note;
}

bool first_log_of_import_refusal(const String &p_path, const String &p_import_refusal) {
	static Mutex mutex; // The editor imports on worker threads.
	static HashSet<uint64_t> named;
	MutexLock lock(mutex);
	const uint64_t key = (p_path + "\n" + p_import_refusal).hash64();
	if (named.has(key)) {
		return false;
	}
	named.insert(key);
	return true;
}

String describe(Problem p_problem, const ImportNote &p_import) {
	// A world whose splats are only in its file has no route at all. One in memory is drawn directly while it is alone.
	const String not_drawn = " It is not drawn.";
	const String effect = " The HLOD route cannot draw it: the world disappears as soon as a splat object is visible in the same scene.";
	const String thinned = " While it is alone it is drawn from memory, and thinned if it does not fit the graphics memory budget.";
	String remedy;
	if (!p_import.refusal.is_empty()) {
		remedy = vformat(" An earlier version of the importer kept it in this format (%s). Reimport it.", p_import.refusal);
	} else {
		remedy = p_import.imported ? " Reimport the .gsplatworld."
								   : " Put the .gsplatworld into the project, so that the editor imports it as a paged package.";
		// save_hlod_paged() writes a world with a tree and its splats in memory; bake_hlod() makes both out of a streamed one.
		remedy += " A script writes a package with GaussianSplatWorld.bake_hlod(), which loads all splats into memory, and then "
				  "GaussianSplatWorld.save_hlod_paged()";
		// The out-of-core builder refuses a file that has a tree already.
		remedy += p_problem == Problem::FILE_BACKED_NO_TREE ? ", or without loading them with GaussianSplatHlodAutoTree.build()." : ".";
	}
	switch (p_problem) {
		case Problem::NONE:
			return String();
		case Problem::IMPORT_FAILED:
			return vformat("The import of %s failed (%s, error %d), so this world is empty.", p_import.failure.source, p_import.failure.reason, p_import.failure.error) +
					not_drawn + " " + p_import.failure.remedy +
					(p_import.copy ? vformat(" This node has a copy of the empty world, which stays empty when the import works again: then assign %s again.", p_import.failure.source)
								   : String());
		case Problem::FILE_BACKED_TREE:
			return "This world is in the old streamable format." + not_drawn + remedy;
		case Problem::FILE_BACKED_NO_TREE:
			return "This world is streamed from its file and has no HLOD tree." + not_drawn + remedy;
		case Problem::ANIMATED_PAYLOAD:
			return "This world's GaussianData has an animation state machine, which nothing renders." + effect + " Remove it with GaussianData.set_animation_state_machine(null).";
		case Problem::SEMANTIC_NO_TREE:
			return "This world carries PLY semantics and has no HLOD tree." + effect + " Bake one with GaussianSplatWorld.bake_hlod().";
		case Problem::LARGE_NO_TREE:
			return vformat("This world has no HLOD tree and more than %d splats, too many to build one when the scene loads.",
						   int64_t(gs_hlod_resident_auto_tree::effective_budget().max_splats)) +
					effect + thinned + " Save it as a .gsplatworld file and import it, or bake a tree with GaussianSplatWorld.bake_hlod().";
		case Problem::TRANSFORM:
			return "This node's transform has a non-uniform scale, a shear or a reflection. The HLOD route places a world only by "
				   "rotation, translation and one uniform scale. While no splat object is visible the world is drawn as if this node had "
				   "no transform, and it disappears as soon as a splat object is visible in the same scene. Bake the transform into the "
				   "world: 'Bake Transform Into World...' in the inspector, or GaussianSplatWorld3D.bake_transform().";
	}
	return String();
}

} // namespace gs_hlod_world_route_check
