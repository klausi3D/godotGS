#include "gs_embedded_splats.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_world.h"
#include "../lod/hlod_world_route_check.h"

#include "core/io/image.h"
#include "core/io/resource_saver.h"
#include "core/object/script_language.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "scene/resources/mesh.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/texture.h"

namespace gs_embedded_splats {

namespace {

bool can_hold_resources(Variant::Type p_type) {
	return p_type == Variant::OBJECT || p_type == Variant::ARRAY || p_type == Variant::DICTIONARY;
}

struct Walker {
	Search found;
	HashSet<const void *> seen;
	// Everything in `seen`. A getter may build its value for the call; if that were freed, the next one could get its address and
	// would be taken for one that was searched already.
	LocalVector<Variant> held;
	HashSet<const GaussianData *> reported_with_world;
	bool bundle = false;
	// Where the search is in the saved resource. Written out for a hit only: formatting every property took longer than the rest.
	Ref<SceneState> main_scene;
	int main_node = 0; // -1: a signal connection, main_property is its signal
	int main_node_property = 0; // -1: the scene that the node instances
	String main_property;

	String where() const {
		if (main_scene.is_null()) {
			return main_property.is_empty() ? String("the resource itself") : vformat("property '%s'", main_property);
		}
		if (main_node < 0) { return vformat("signal '%s'", main_property); }
		const String path = String(main_scene->get_node_path(main_node));
		const String node = path == "." ? String(main_scene->get_node_name(main_node)) : path.trim_prefix("./");
		return main_node_property < 0 ? vformat("node '%s', instanced scene", node)
									  : vformat("node '%s', property '%s'", node, main_scene->get_node_property_name(main_node, main_node_property));
	}

	bool enter(const Variant &p_value, const void *p_id, uint64_t p_values, int p_depth) {
		if (p_depth > MAX_DEPTH || found.values + p_values > MAX_VALUES) {
			found.complete = false;
			return false;
		}
		if (seen.has(p_id)) {
			return false;
		}
		seen.insert(p_id);
		held.push_back(p_value);
		found.values += p_values;
		return true;
	}

	void visit(const Variant &p_value, int p_depth) {
		switch (p_value.get_type()) {
			case Variant::OBJECT: {
				visit_resource(p_value, p_depth, false);
			} break;
			case Variant::ARRAY: {
				const Array array = p_value;
				const Variant::Type element = Variant::Type(array.get_typed_builtin());
				if (array.is_typed() && !can_hold_resources(element)) { return; }
				if (!enter(array, array.id(), array.size(), p_depth)) { return; }
				for (const Variant &value : array) {
					if (can_hold_resources(value.get_type())) { visit(value, p_depth + 1); }
				}
			} break;
			case Variant::DICTIONARY: {
				const Dictionary dictionary = p_value;
				if (!enter(dictionary, dictionary.id(), dictionary.size(), p_depth)) { return; }
				for (const KeyValue<Variant, Variant> &entry : dictionary) {
					if (can_hold_resources(entry.key.get_type())) { visit(entry.key, p_depth + 1); }
					if (can_hold_resources(entry.value.get_type())) { visit(entry.value, p_depth + 1); }
				}
			} break;
			default: {
			}
		}
	}

	void visit_resource(const Ref<Resource> &p_resource, int p_depth, bool p_main) {
		if (p_resource.is_null() || (!p_main && !bundle && !p_resource->is_built_in()) ||
				bool(p_resource->get_meta(SNAME("_skip_save_"), false)) || !enter(p_resource, p_resource.ptr(), 1, p_depth)) {
			return;
		}
		const GaussianSplatWorld *world = Object::cast_to<GaussianSplatWorld>(*p_resource);
		const GaussianData *data = Object::cast_to<GaussianData>(*p_resource);
		const uint64_t splats = world ? uint64_t(world->get_splat_count()) : data && !reported_with_world.has(data) ? uint64_t(data->get_count()) : 0u;
		const gs_hlod_world_route_check::ImportFailure failure = world ? gs_hlod_world_route_check::import_failure(*world) : gs_hlod_world_route_check::ImportFailure();
		if (splats > 0 || failure.failed) { found.places.push_back({ p_resource, where(), splats, failure.source }); }
		if (world) { reported_with_world.insert(*world->get_gaussian_data()); } // One loss, not two. The rest of the world is searched like any resource.
		if (Object::cast_to<Script>(*p_resource)) { return; }
		const PackedScene *scene = Object::cast_to<PackedScene>(*p_resource);
		if (scene) { visit_scene(scene->get_state(), p_depth, p_main); } // Its own metadata follows below.
		// The payload getters of these copy or read back whole buffers. Of the payload only the materials of a mesh can hold more.
		if (const ArrayMesh *mesh = Object::cast_to<ArrayMesh>(*p_resource)) {
			for (int surface = 0; surface < mesh->get_surface_count(); ++surface) { visit_resource(mesh->surface_get_material(surface), p_depth + 1, false); }
		}
		const bool payload = scene || Object::cast_to<Image>(*p_resource) || Object::cast_to<Texture>(*p_resource) || Object::cast_to<Mesh>(*p_resource);
		List<PropertyInfo> properties;
		p_resource->get_property_list(&properties);
		for (const PropertyInfo &property : properties) {
			if (!(property.usage & PROPERTY_USAGE_STORAGE) || (property.type != Variant::NIL && !can_hold_resources(property.type))) { continue; }
			const bool own = (property.usage & PROPERTY_USAGE_SCRIPT_VARIABLE) || property.name.begins_with("metadata/");
			if (payload && !own && (property.type != Variant::OBJECT || property.hint_string == "Image")) { continue; }
			if (p_main) { main_property = property.name; }
			visit(p_resource->get(property.name), p_depth + 1);
		}
	}

	void visit_scene(const Ref<SceneState> &p_state, int p_depth, bool p_main) {
		if (p_state.is_null()) { return; }
		if (p_main) { main_scene = p_state; }
		for (int node = 0; node < p_state->get_node_count(); ++node) {
			for (int property = 0; property < p_state->get_node_property_count(node); ++property) {
				const Variant value = p_state->get_node_property_value(node, property);
				if (!can_hold_resources(value.get_type())) { continue; }
				if (p_main) {
					main_node = node;
					main_node_property = property;
				}
				visit(value, p_depth + 1);
			}
			if (!p_state->is_node_instance_placeholder(node)) {
				if (p_main) {
					main_node = node;
					main_node_property = -1;
				}
				// The instanced scene, or for the root the inherited one: a reference, but stored as well when bundling.
				visit_resource(p_state->get_node_instance(node), p_depth + 1, false);
			}
		}
		for (int connection = 0; connection < p_state->get_connection_count(); ++connection) {
			if (p_main) {
				main_node = -1;
				main_property = p_state->get_connection_signal(connection);
			}
			visit(p_state->get_connection_binds(connection), p_depth + 1);
		}
		if (p_main) { main_scene.unref(); }
	}
};

} // namespace

Search find(const Ref<Resource> &p_resource, uint32_t p_flags) {
	Walker walker;
	walker.bundle = p_flags & ResourceSaver::FLAG_BUNDLE_RESOURCES;
	walker.visit_resource(p_resource, 0, true);
	return walker.found;
}

void report(const Search &p_search, const String &p_path) {
	if (p_search.places.is_empty()) {
		if (!p_search.complete) {
			WARN_PRINT(vformat("'%s' is nested too deeply or too large to be searched for splats that it cannot hold.", p_path));
		}
		return;
	}
	constexpr int LISTED = 10;
	String lost, copies;
	int lost_count = 0, copy_count = 0;
	for (const Place &place : p_search.places) {
		const bool copy = place.splats == 0;
		int &count = copy ? copy_count : lost_count;
		if (++count <= LISTED) {
			String &list = copy ? copies : lost;
			list += (list.is_empty() ? "" : "; ") + (copy ? vformat("%s (for %s)", place.where, place.failed_source)
														   : vformat("%s (%s, %d splats)", place.where, place.holder->get_class(), place.splats));
		}
	}
	if (lost_count > LISTED) { lost += vformat("; and %d more", lost_count - LISTED); }
	if (copy_count > LISTED) { copies += vformat("; and %d more", copy_count - LISTED); }
	const char *stopped = p_search.complete ? "" : " The search stopped at its limit, so there may be more.";
	if (lost_count > 0) {
		ERR_PRINT_ED(vformat("'%s' was saved without splats that have no file of their own, and they are lost when it is loaded again: %s. A scene or "
							 "resource file cannot hold them. Write a GaussianSplatWorld with save_to_file() to a .gsplatworld file, a GaussianData to "
							 "a .ply file, and use the loaded file instead. In the editor, 'Save World as File' in the inspector of a "
							 "GaussianSplatWorld3D does that.%s",
				p_path, lost, stopped));
	}
	if (copy_count > 0) {
		ERR_PRINT_ED(vformat("'%s' was saved with a copy of the empty world of a failed import in place of the file: %s. The copy stays empty when the "
							 "import works again. Assign the file itself again.%s",
				p_path, copies, stopped));
	}
}

} // namespace gs_embedded_splats
