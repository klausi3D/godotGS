#pragma once

#include "core/io/resource.h"

// Keeps the source file of an imported splat resource from being overwritten by saving the resource.
//
// The editor saves every cached resource that is marked as edited to its own path (EditorNode::_save_external_resources()),
// and for an imported resource that path is the SOURCE file. Two things made that destroy a world:
//   - a reimport marks the loaded resource as edited: Resource::reload_from_file() copies the new state through
//     Object::set(). GaussianEditorPlugin takes that mark back (clear_reload_mark()).
//   - when GaussianSplatWorld's own saver fails, as it must for a V4 paged world, which has no splats in memory,
//     ResourceSaver tries the next one. The engine's binary saver accepts the same extension and wrote an empty world.
//
// install() registers three savers: one that refuses such a save with a message, GaussianSplatWorld's own one, and the
// engine's binary saver without the .gsplatworld files of a world. When gaussian_splat_world.h can change (it is a source of
// the big test world's cache key), dropping GaussianSplatWorld::get_base_extension() makes the third one unnecessary.
namespace gs_import_source_guard {

void install();
void uninstall();

// True when p_path is a source file the editor imports: there is an .import file beside it, and its importer is not "keep".
bool is_import_source(const String &p_path);
// True for a splat world or asset that came from p_path through the importer. A newly built one is not: writing it over an
// existing source file is how a bake script updates its output.
bool protects(const Ref<Resource> &p_resource, const String &p_path);
// After the editor reloaded p_path from its import: the resource is what the file says, not a change of the user.
void clear_reload_mark(const String &p_path);

} // namespace gs_import_source_guard
