#include "gaussian_splat_hlod_runtime_data.h"

#include "gaussian_splat_world.h"

#include <algorithm>

bool gs_hlod_runtime::allocation_bytes(uint64_t p_count, uint64_t p_stride, uint64_t &r_bytes, uint64_t p_size_limit) {
	r_bytes = 0;
	if (p_count == 0) {
		return true;
	}
	if (p_stride == 0 || p_count > UINT64_MAX / p_stride) {
		return false;
	}
	const uint64_t payload = p_count * p_stride;
	uint64_t rounded = 1;
	while (rounded < payload) {
		if (rounded > UINT64_MAX / 2) {
			return false;
		}
		rounded *= 2;
	}
	if (p_size_limit < 16 || rounded > p_size_limit - 16) {
		return false;
	}
	r_bytes = rounded + 16;
	return true;
}

const char *gs_hlod_runtime::source_admission_refusal(uint64_t p_leaf_splats, uint64_t p_interior_splats, uint64_t p_nodes) {
	if (p_leaf_splats > GaussianSplatHlodRuntimeData::MAX_PAYLOAD ||
			p_interior_splats > GaussianSplatHlodRuntimeData::MAX_PAYLOAD - p_leaf_splats ||
			p_nodes > GaussianSplatHlodRuntimeData::MAX_NODES) {
		return "hlod_source_admission_limit";
	}
	return nullptr;
}

bool GaussianSplatHlodRuntimeData::is_current() const {
	const GaussianSplatWorld *world = Object::cast_to<GaussianSplatWorld>(source_world.ptr());
	return world && world->is_hlod_runtime_snapshot_current(*this);
}

void GaussianSplatHlodRuntimeData::prepare_placement_reserve(uint32_t p_page_splats) {
	max_node_payload_count = 0;
	placement_node_pages = 0;
	placement_page_splats = p_page_splats;
	for (int64_t i = 0; i < nodes.size(); ++i) {
		if (!is_stale(uint32_t(i))) {
			const uint32_t count = nodes[i].topology.payload_count;
			max_node_payload_count = MAX(max_node_payload_count, count);
			if (p_page_splats != 0) {
				placement_node_pages += (uint64_t(count) + p_page_splats - 1u) / p_page_splats;
			}
		}
	}
	placement_reserve_prepared = true;
}

bool GaussianSplatHlodRuntimeData::sort_edited_by_base() {
	if (edited_by_base.resize(edited.size()) != OK) {
		return false;
	}
	uint32_t *order = edited_by_base.ptrw();
	for (int64_t i = 0; i < edited.size(); ++i) {
		order[i] = uint32_t(i);
	}
	const EditedLeaf *leaf = edited.ptr();
	std::sort(order, order + edited.size(), [leaf](uint32_t p_a, uint32_t p_b) { return leaf[p_a].base_first < leaf[p_b].base_first; });
	return true;
}

// Called for every splat that is read by its index. The ranges are leaves of one tree, so they do not overlap.
bool GaussianSplatHlodRuntimeData::index_in_edited_leaf(uint64_t p_index) const {
	ERR_FAIL_COND_V_MSG(edited_by_base.size() != edited.size(), true, "`edited` was changed without sort_edited_by_base(), so no payload index can be trusted.");
	int64_t low = 0, high = edited_by_base.size(); // the first range that begins after p_index
	while (low < high) {
		const int64_t middle = low + (high - low) / 2;
		if (edited[edited_by_base[middle]].base_first <= p_index) {
			low = middle + 1;
		} else {
			high = middle;
		}
	}
	if (low == 0) {
		return false;
	}
	const EditedLeaf &leaf = edited[edited_by_base[low - 1]];
	return p_index - leaf.base_first < leaf.base_count;
}

const Gaussian &GaussianSplatHlodRuntimeData::gaussian(uint64_t p_index) const {
	static const Gaussian paged_placeholder;
	ERR_FAIL_COND_V_MSG(index_in_edited_leaf(p_index), paged_placeholder, "The payload index lies in an edited leaf; read the node through the edit overlay.");
	ERR_FAIL_COND_V_MSG(is_paged(), paged_placeholder, "A paged HLOD snapshot holds no resident payload; read the node through its paged source.");
	return p_index < leaf_count ? leaves.get_gaussians()[p_index] : parents[p_index - leaf_count];
}

const Vector3 *GaussianSplatHlodRuntimeData::sh(uint64_t p_index) const {
	ERR_FAIL_COND_V_MSG(index_in_edited_leaf(p_index), nullptr, "The payload index lies in an edited leaf; read the node through the edit overlay.");
	ERR_FAIL_COND_V_MSG(is_paged(), nullptr, "A paged HLOD snapshot holds no resident payload; read the node through its paged source.");
	if (high_order_count == 0) {
		return nullptr;
	}
	return p_index < leaf_count ? leaves.get_sh_high_order().ptr() + p_index * high_order_count :
			parent_sh.ptr() + (p_index - leaf_count) * high_order_count;
}

const GaussianSplatHlodRuntimeData::EditedLeaf *GaussianSplatHlodRuntimeData::find_edited(uint32_t p_node) const {
	int64_t low = 0, high = edited.size();
	while (low < high) {
		const int64_t mid = low + (high - low) / 2;
		if (edited[mid].node < p_node) {
			low = mid + 1;
		} else {
			high = mid;
		}
	}
	return (low < edited.size() && edited[low].node == p_node) ? &edited[low] : nullptr;
}

uint64_t GaussianSplatHlodRuntimeData::node_content_revision(uint32_t p_node) const {
	const EditedLeaf *leaf = find_edited(p_node);
	return leaf ? ((uint64_t(1) << 63) | (leaf->revision & ~(uint64_t(1) << 63))) : source_revision;
}
