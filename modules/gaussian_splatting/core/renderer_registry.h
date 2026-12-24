#ifndef GS_RENDERER_REGISTRY_H
#define GS_RENDERER_REGISTRY_H

#include "core/object/ref_counted.h"
#include "core/os/mutex.h"
#include "core/templates/local_vector.h"

// The live renderers of one kind, for readers that hold no reference of their own (performance monitors, diagnostics).
//
// A renderer adds itself in its constructor and removes itself in its destructor. The last reference can fall on the render
// thread while the main thread adds another renderer or walks the list, so a raw pointer from the list may be freed at any
// moment. A reader therefore takes references under the mutex and uses the renderers after it is released:
//
//     LocalVector<Ref<GaussianSplatRenderer>> renderers; // Before hold(), so that the references go after the mutex.
//     registry.hold(renderers);
//     for (const Ref<GaussianSplatRenderer> &renderer : renderers) { ... }
//
// Nothing calls into a renderer under the mutex: a renderer may wait for the render thread, and that thread may be waiting for
// the mutex in a destructor.
template <typename T>
class GaussianRendererRegistry {
	mutable BinaryMutex mutex;
	LocalVector<T *> entries;
	T *latest = nullptr;

public:
	void add(T *p_renderer) {
		MutexLock lock(mutex);
		if (!entries.has(p_renderer)) {
			entries.push_back(p_renderer);
		}
		latest = p_renderer;
	}

	void remove(T *p_renderer) {
		MutexLock lock(mutex);
		entries.erase(p_renderer);
		if (latest == p_renderer) {
			latest = entries.is_empty() ? nullptr : entries[0];
		}
	}

	void clear() {
		MutexLock lock(mutex);
		entries.clear();
		latest = nullptr;
	}

	// Fills p_renderers, which has to be empty, with the live renderers in the order they were added. Returns the index of the one
	// added last (0 if that one is not among them, -1 for an empty list).
	int hold(LocalVector<Ref<T>> &r_renderers) const {
		ERR_FAIL_COND_V(!r_renderers.is_empty(), -1); // Emptying it here would let references go under the mutex.
		MutexLock lock(mutex);
		int latest_index = -1;
		for (T *entry : entries) {
			// Not referenced yet: it is still being constructed, and the first reference, given up here, would free it.
			if (!entry->is_referenced()) {
				continue;
			}
			// Its count is 0: it is being destroyed. The reference stays empty. Reading it is safe because its destructor waits
			// for the mutex in remove().
			const Ref<T> renderer(entry);
			if (renderer.is_null()) {
				continue;
			}
			if (latest_index < 0 || entry == latest) {
				latest_index = int(r_renderers.size());
			}
			r_renderers.push_back(renderer);
		}
		return latest_index;
	}
};

#endif // GS_RENDERER_REGISTRY_H
