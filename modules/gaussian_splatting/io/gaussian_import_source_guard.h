#pragma once

#include "core/io/resource.h"

// Keeps saving a splat resource from destroying data: the source file of an imported one, and the splats of a world.
//
// The editor saves every cached resource that is marked as edited to its own path (EditorNode::_save_external_resources()),
// and for an imported resource that path is the SOURCE file. Two things made that destroy a world:
//   - a reimport marks the loaded resource as edited: Resource::reload_from_file() copies the new state through
//     Object::set(). GaussianEditorPlugin takes that mark back (before_reimport(), after_reimport(), after_reload()).
//   - when GaussianSplatWorld's own saver fails, as it must for a V4 paged world, which has no splats in memory,
//     ResourceSaver tries the next one. The engine's binary saver accepts the same extension and wrote an empty world.
// The engine's text and binary savers do the same to a .tres or .res of any world: GaussianData does not store its splats as
// properties, so the file holds none, and they report success.
//
// install() registers a saver that refuses these saves with a message and GaussianSplatWorld's own one, and replaces the
// engine's text and binary savers by ones that decline them as well, because ResourceSaver goes on to the next saver after
// an error. When gaussian_splat_world.h can change (it is a source of the big test world's cache key), dropping
// GaussianSplatWorld::get_base_extension() takes .gsplatworld out of the binary saver's reach.
namespace gs_import_source_guard {

void install();
void uninstall();

// True when p_path is a source file the editor imports: there is an .import file beside it, and its importer is not "keep".
bool is_import_source(const String &p_path);
// True for a splat world or asset that came from p_path through the importer. A newly built one is not: writing it over an
// existing source file is how a bake script updates its output.
bool protects(const Ref<Resource> &p_resource, const String &p_path);
// True for a world with splats that saving to p_path would leave without them: a .tres or .res never holds splats, and no
// saver can write a paged world, whose splats are not in memory, as .gsplatworld.
bool loses_splats(const Ref<Resource> &p_resource, const String &p_path);

#ifdef TOOLS_ENABLED
// Around a reimport: a reload marks the resource as edited, and that is not a change of the user. A reimport that failed
// reloads nothing; the resource then keeps the mark it had. Main thread.
void before_reimport(const String &p_path);
void after_reimport(const String &p_path);
// After the editor reloaded a file that is not imported.
void after_reload(const String &p_path);
#endif

} // namespace gs_import_source_guard
