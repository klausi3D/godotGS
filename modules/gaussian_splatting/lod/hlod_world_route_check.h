#pragma once

#include "core/object/ref_counted.h"
#include "core/string/ustring.h"

class GaussianSplatWorld;

// What keeps a world off the HLOD route, told from the loaded world alone (plan 2.3 and 2.8). The route draws a world only
// from an HLOD snapshot (lod/hlod_auto_route.h). A world without one is drawn from memory while it is alone, if its splats are
// in memory; streamed from its file it is not drawn. Next to a visible splat object it is not drawn at all, because the objects
// take the HLOD route. GaussianSplatWorld3D's configuration
// and runtime warnings and the export preflight share this check, so they cannot disagree.
// A paged world has no problem of its own. What keeps it off the route is the node's transform (TRANSFORM) or a setting. It then
// has to fit into memory, and where it does not the node says that instead (GaussianSplatWorld3D::_paged_memory_problem()).
namespace gs_hlod_world_route_check {

enum class Problem {
	NONE,
	IMPORT_FAILED, // an empty world that the importer wrote because its source could not become a package
	FILE_BACKED_TREE, // a tree over a file-backed payload: the importer's streamable copy, version 7 and before
	FILE_BACKED_NO_TREE, // a streamed or plain-GSQ world without a tree
	ANIMATED_PAYLOAD, // the snapshot refuses a payload with an AnimationStateMachine
	SEMANTIC_NO_TREE, // no tree, and the automatic one does not take a payload with PLY semantics
	LARGE_NO_TREE, // no tree, and too many splats for the automatic one (lod/hlod_resident_auto_tree.h)
	TRANSFORM, // the node's, not the world's: a transform the route cannot place (renderer/hlod_world_placement.h); never from find()
};

Problem find(const GaussianSplatWorld &p_world);
// There are no splats, or only in a file that no route reads: not drawn whatever lod/hlod_runtime_cut_enabled says.
inline bool never_drawn(Problem p_problem) {
	return p_problem == Problem::IMPORT_FAILED || p_problem == Problem::FILE_BACKED_TREE || p_problem == Problem::FILE_BACKED_NO_TREE;
}

// What the importer writes when a source cannot become a package: a world without splats that says why. A failed import would
// take the world out of every scene that uses it (the editor drops the reference when the scene is saved). The reason is in the
// file, because an exported game has no import metadata: GaussianSplatWorld.metadata["gs_import_failure"], a Dictionary.
struct ImportFailure {
	bool failed = false;
	String source; // the file that was imported
	String reason; // the importer's key
	String remedy; // what to do about it, for the user
	int error = 0;
	bool temporary = false; // a full disk or a busy file: the source itself may be fine
};
ImportFailure import_failure(const GaussianSplatWorld &p_world);
Ref<GaussianSplatWorld> make_failed_import(const ImportFailure &p_failure);
struct ImportNote {
	bool imported = false; // The file has an .import, so "Reimport" is advice that can be followed.
	String refusal; // Why the import made no package (paged_v4_refusal in the import metadata); empty if it did.
	ImportFailure failure; // of an IMPORT_FAILED world, from the world itself
	bool copy = false; // The world is stored in a scene and does not refer to its file.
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
