#pragma once

#include "core/string/ustring.h"

class GaussianSplatWorld;

// What keeps a world off the HLOD route, told from the loaded world alone (plan 2.3 and 2.8). The route draws a world only
// from an HLOD snapshot (lod/hlod_auto_route.h). A world without one draws on the chunk route while it is alone; next to a
// visible splat object it is not drawn at all, because the objects take the HLOD route. GaussianSplatWorld3D's configuration
// and runtime warnings and the export preflight share this check, so they cannot disagree.
// A paged world has no problem of its own. What keeps it off the route is the node's transform or a setting; the node then
// loads it into memory and says so in the log, not in the scene tree.
namespace gs_hlod_world_route_check {

enum class Problem {
	NONE,
	FILE_BACKED_TREE, // a tree over a file-backed payload: the importer's streamable copy, version 7 and before
	FILE_BACKED_NO_TREE, // a streamed or plain-GSQ world without a tree
	ANIMATED_PAYLOAD, // the snapshot refuses a payload with an AnimationStateMachine
	SEMANTIC_NO_TREE, // no tree, and the automatic one does not take a payload with PLY semantics
	LARGE_NO_TREE, // no tree, and too many splats for the automatic one (lod/hlod_resident_auto_tree.h)
};

Problem find(const GaussianSplatWorld &p_world);
// What is wrong and what to do, for the user. Empty for NONE.
String describe(Problem p_problem);

} // namespace gs_hlod_world_route_check
