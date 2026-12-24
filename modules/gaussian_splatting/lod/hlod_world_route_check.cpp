#include "hlod_world_route_check.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_world.h"
#include "hlod_resident_auto_tree.h"

namespace gs_hlod_world_route_check {

Problem find(const GaussianSplatWorld &p_world) {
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

String describe(Problem p_problem) {
	const String effect = " The HLOD route cannot draw it: the world disappears as soon as a splat object is visible in the same scene.";
	const String reimport = " Reimport the .gsplatworld with 'Hlod > World Format' set to Automatic (the default), which says "
							"why if it has to keep the old format, or write a package with GaussianSplatWorld.save_hlod_paged().";
	switch (p_problem) {
		case Problem::NONE:
			return String();
		case Problem::FILE_BACKED_TREE:
			return "This world is in the old streamable format." + effect + reimport;
		case Problem::FILE_BACKED_NO_TREE:
			return "This world is streamed from its file and has no HLOD tree." + effect + reimport;
		case Problem::ANIMATED_PAYLOAD:
			return "This world's GaussianData has an animation state machine, which nothing renders." + effect + " Remove it with GaussianData.set_animation_state_machine(null).";
		case Problem::SEMANTIC_NO_TREE:
			return "This world carries PLY semantics and has no HLOD tree." + effect + " Bake one with GaussianSplatWorld.bake_hlod().";
		case Problem::LARGE_NO_TREE:
			return vformat("This world has no HLOD tree and more than %d splats, too many to build one when the scene loads.",
						   int64_t(gs_hlod_resident_auto_tree::effective_budget().max_splats)) +
					effect + " Save it as a .gsplatworld file and import it, or bake a tree with GaussianSplatWorld.bake_hlod().";
		case Problem::TRANSFORM:
			return "This node's transform has a non-uniform scale, a shear or a reflection. The HLOD route places a world only by "
				   "rotation, translation and one uniform scale. While no splat object is visible the world is drawn as if this node had "
				   "no transform, and it disappears as soon as a splat object is visible in the same scene. Bake the transform into the "
				   "world: 'Bake Transform Into World...' in the inspector, or GaussianSplatWorld3D.bake_transform().";
	}
	return String();
}

} // namespace gs_hlod_world_route_check
