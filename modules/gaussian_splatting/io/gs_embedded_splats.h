#pragma once

#include "core/io/resource.h"
#include "core/templates/vector.h"

// Splats that a scene or resource file loses (#1795). GaussianSplatWorld and GaussianData do not store their splats as
// properties, so one that has no file of its own and is stored inside a .tscn, .scn, .tres or .res is empty when that file is
// loaded again. The savers (gaussian_import_source_guard.cpp) call before_save() and report(). GaussianSplatAsset stores its
// arrays and loses nothing.
namespace gs_embedded_splats {

struct Place {
	Ref<Resource> holder; // the world or the GaussianData
	String where; // node and property, or property
	uint64_t splats = 0;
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

// The editor's way to give worlds a file of their own before a scene is written. Called for every PackedScene, also with
// nothing found. A holder that has a path afterwards is stored as a reference and loses nothing.
using Offer = void (*)(const Vector<Place> &p_places, const String &p_scene_path);
void set_offer(Offer p_offer);

Search before_save(const Ref<Resource> &p_resource, const String &p_path, uint32_t p_flags);
// Prints one error that names the places, or nothing.
void report(const Search &p_search, const String &p_path);

} // namespace gs_embedded_splats
