#ifndef GS_LOW_PASS_COMPENSATION_H
#define GS_LOW_PASS_COMPENSATION_H

// Who gets the opacity compensation for the screen-space low-pass (#1173, #1737). Binning adds 0.3 px² to every projected
// covariance. Compensation scales the opacity by sqrt(det(cov) / det(cov + low_pass)), so a splat far below one pixel does
// not cover more than it should. The host decides once per instance row and sets GS_INSTANCE_FLAG_ANTIALIASED; the shaders
// hold no policy, except that the binner compensates every row's sub-pixel splats, fully below its sub-pixel edge and fading
// out 0.7 px above it, because it thins instead of dropping them (#1851). Shadow casters do not read the flag: an occluder there is one splat whose own alpha reaches 0.5, so
// compensation would remove the shadows of finely splatted scans.

#include "gaussian_splat_hlod_tree.h"
#include "gs_project_settings.h"

namespace gs_low_pass {

// What the asset records about its training. PLY files record nothing.
enum Training {
	TRAINING_UNRECORDED,
	TRAINING_CLASSIC,
	TRAINING_ANTIALIASED,
};

// The rule below the node's own Off/On, which wins over it.
inline bool compensates(Mode p_mode, Training p_training, bool p_merged_levels) {
	if (p_training == TRAINING_ANTIALIASED) {
		return true;
	}
	switch (p_mode) {
		case MODE_ALWAYS:
			return p_training != TRAINING_CLASSIC;
		case MODE_OFF:
			return false;
		case MODE_AUTOMATIC:
			break;
	}
	return !p_merged_levels;
}

// A level above the leaves, merged or selected, stands in for splats that are not drawn.
inline bool has_merged_levels(const GaussianSplatHlodTree &p_tree) {
	for (const GaussianSplatHlodNode &node : p_tree.nodes) {
		if (node.get_kind() != gs_hlod::NODE_KIND_LEAF) {
			return true;
		}
	}
	return false;
}

// Whether a world counts as one with merged levels, per submission: read from the submitted world's tree, which a file
// brings along whatever route draws it. A shown world can lose an automatic tree without showing anything else (a
// demotion, an edit, a transform the route cannot place). The answer then stays while world and payload are the same
// objects, so the brightness does not jump; another payload and apply_world() decide again. Main thread.
class WorldAnswer {
	ObjectID world;
	ObjectID payload; // The world's GaussianData; invalid while only a file holds it, then the world's own tree decides.
	bool merged = true;

public:
	bool resolve(ObjectID p_world, ObjectID p_payload, const GaussianSplatHlodTree &p_tree) {
		const bool same = p_payload.is_valid() && p_world == world && p_payload == payload;
		merged = has_merged_levels(p_tree) || (same && merged);
		world = p_world;
		payload = p_payload;
		return merged;
	}
};

} // namespace gs_low_pass

#endif // GS_LOW_PASS_COMPENSATION_H
