#pragma once

#ifdef TOOLS_ENABLED

#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_io.h"
#include "../io/resource_importer_gsplatworld.h"
#include "../lod/hlod_world_route_check.h"

namespace TestImportOutcome {

// The error of importing p_source to p_base. A source that cannot be read as a world gives an empty world that records the error
// (lod/hlod_world_route_check.h), so import() itself returns OK. OK here means that the import made a world with its splats.
inline Error import_error(const Ref<ResourceImporterGSplatWorld> &p_importer, const String &p_source, const String &p_base) {
	Variant metadata;
	const Error error = p_importer->import(ResourceUID::INVALID_ID, p_source, p_base, HashMap<StringName, Variant>(), nullptr, nullptr, &metadata);
	if (error != OK) {
		return ERR_BUG; // Not even the empty world: no damaged source may do that.
	}
	Error loaded = OK;
	ResourceFormatLoaderGaussianSplatWorld loader;
	const Ref<GaussianSplatWorld> world = loader.load(p_base + ".gsplatworld", "", &loaded);
	if (world.is_null()) {
		return ERR_BUG;
	}
	const gs_hlod_world_route_check::ImportFailure failure = gs_hlod_world_route_check::import_failure(**world);
	return !failure.failed ? OK : failure.source == p_source && failure.error != int(OK) ? Error(failure.error) : ERR_BUG;
}

} // namespace TestImportOutcome

#endif // TOOLS_ENABLED
