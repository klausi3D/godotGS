#pragma once

#include "core/string/ustring.h"

class GaussianSplatWorld;

// What keeps a world off the HLOD route, told from the loaded world alone (plan 2.3 and 2.8). The route draws a world only
// from an HLOD snapshot (lod/hlod_auto_route.h). A world without one draws on the chunk route while it is alone; next to a
// visible splat object it is not drawn at all, because the objects take the HLOD route. GaussianSplatWorld3D's configuration
// and runtime warnings and the export preflight share this check, so they cannot disagree.
// A paged world has no problem of its own. What keeps it off the route is the node's transform (TRANSFORM) or a setting. It then
// has to fit into memory, and where it does not the node says that instead (GaussianSplatWorld3D::_paged_memory_problem()).
namespace gs_hlod_world_route_check {

enum class Problem {
	NONE,
	FILE_BACKED_TREE, // a tree over a file-backed payload: the importer's streamable copy, version 7 and before
	FILE_BACKED_NO_TREE, // a streamed or plain-GSQ world without a tree
	ANIMATED_PAYLOAD, // the snapshot refuses a payload with an AnimationStateMachine
	SEMANTIC_NO_TREE, // no tree, and the automatic one does not take a payload with PLY semantics
	LARGE_NO_TREE, // no tree, and too many splats for the automatic one (lod/hlod_resident_auto_tree.h)
	TRANSFORM, // the node's, not the world's: a transform the route cannot place (renderer/hlod_world_placement.h); never from find()
};

Problem find(const GaussianSplatWorld &p_world);
struct ImportNote {
	bool imported = false; // The file has an .import, so "Reimport" is advice that can be followed.
	String refusal; // Why the import kept the old format (paged_v4_refusal in the import metadata); empty if it did not refuse.
};
// Reads the .import file of the world. Call it only where a warning is due.
ImportNote import_note(const GaussianSplatWorld &p_world);
// Whether the log of this session has not yet named this refusal of this file, and notes it as named. The import's own warning
// comes first in the editor; the nodes that show the world do not repeat it (their scene-tree warning stays).
bool first_log_of_import_refusal(const String &p_path, const String &p_import_refusal);
// What is wrong and what to do, for the user. Empty for NONE. With an import refusal, the usual advice to import with Automatic is
// what led here, so the text names the refusal instead.
String describe(Problem p_problem, const ImportNote &p_import = ImportNote());

} // namespace gs_hlod_world_route_check
