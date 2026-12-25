#pragma once

#include "core/io/resource.h"
#include "core/templates/vector.h"

// Splats that a scene or resource file loses (#1795). GaussianSplatWorld and GaussianData do not store their splats as
// properties, so one that has no file of its own and is stored inside a .tscn, .scn, .tres or .res is empty when that file is
// loaded again. The savers (gaussian_import_source_guard.cpp) search what they write and report it; the inspector of a
// GaussianSplatWorld3D offers the way out (editor/gaussian_world_file_plugin.h). GaussianSplatAsset stores its arrays and loses
// nothing.
// A copy of the empty world of a failed import (lod/hlod_world_route_check.h) loses no splats, but its reference to the file: it
// stays empty when the import works again. The search finds it, too.
namespace gs_embedded_splats {

struct Place {
	Ref<Resource> holder; // the world or the GaussianData
	String where; // node and property, or property
	uint64_t splats = 0;
	String failed_source; // for a copy of the empty world of a failed import: the file it stands for
};

struct Search {
	Vector<Place> places; // each holder once, at the first place it was found
	uint64_t values = 0; // array and dictionary entries looked at
	bool complete = true; // false: stopped at a limit below
};

constexpr uint64_t MAX_VALUES = 50000000;
constexpr int MAX_DEPTH = 64;

// What saving p_resource would lose. Looks at what the savers write: built-in resources, or all with
// ResourceSaver::FLAG_BUNDLE_RESOURCES. Every resource, array and dictionary is visited once, so cycles end.
Search find(const Ref<Resource> &p_resource, uint32_t p_flags = 0);

// Prints one error that names the places, or nothing.
void report(const Search &p_search, const String &p_path);

} // namespace gs_embedded_splats
