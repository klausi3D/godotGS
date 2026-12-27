#ifndef GS_TRANSPARENT_ORDER_H
#define GS_TRANSPARENT_ORDER_H

#include "core/math/aabb.h"
#include "core/math/transform_3d.h"
#include "core/templates/local_vector.h"

// #1859: where a transparent object lies relative to the splats of a view, decided from world-space boxes. Only what holds for
// every ray of the view is reported; everything else has to be sorted per pixel.
namespace gs_transparent_order {

struct View {
    Vector3 origin;
    Vector3 forward;
    bool orthogonal = false;

    View() {}
    View(const Transform3D &p_camera, bool p_orthogonal) :
            origin(p_camera.origin), forward(-p_camera.basis.get_column(Vector3::AXIS_Z).normalized()), orthogonal(p_orthogonal) {}
};

// True if no ray of the view meets p_far before p_near: a plane separates the boxes, with the camera on the side of p_near.
// The planes tried are the axis planes of the world (a tree on the shore of a lake) and the one across the view.
inline bool is_behind(const AABB &p_far, const AABB &p_near, const View &p_view) {
    for (int axis = 0; axis < 3; axis++) {
        const real_t eye = p_view.origin[axis];
        const real_t direction = p_view.forward[axis];
        const real_t far_min = p_far.position[axis];
        const real_t far_max = far_min + p_far.size[axis];
        if (p_near.position[axis] + p_near.size[axis] <= far_min && (p_view.orthogonal ? direction >= 0 : eye <= far_min)) {
            return true;
        }
        if (p_near.position[axis] >= far_max && (p_view.orthogonal ? direction <= 0 : eye >= far_max)) {
            return true;
        }
    }
    const Vector3 extent_axis = p_view.forward.abs();
    const real_t near_end = (p_near.get_center() - p_view.origin).dot(p_view.forward) + (p_near.size * 0.5).dot(extent_axis);
    const real_t far_begin = (p_far.get_center() - p_view.origin).dot(p_view.forward) - (p_far.size * 0.5).dot(extent_axis);
    return near_end <= far_begin && (p_view.orthogonal || far_begin >= 0);
}

// The boxes of the splat objects of one view.
class SplatBounds {
    // Above this, the objects are taken as one box: it costs only that more transparent objects are sorted per pixel.
    static constexpr uint32_t MAX_BOXES = 64;

    LocalVector<AABB> boxes;
    AABB all;
    bool unknown = false; // An object without bounds can be anywhere.

    // p_test(box) must hold for a box if it holds for a larger one.
    template <typename Test>
    bool _all(Test p_test) const {
        if (unknown) {
            return false;
        }
        if (p_test(all)) {
            return true;
        }
        if (boxes.size() > MAX_BOXES) {
            return false;
        }
        for (const AABB &box : boxes) {
            if (!p_test(box)) {
                return false;
            }
        }
        return true;
    }

public:
    void add(const AABB &p_box) {
        if (!p_box.has_surface()) {
            unknown = true;
            return;
        }
        if (boxes.is_empty()) {
            all = p_box;
        } else {
            all.merge_with(p_box);
        }
        boxes.push_back(p_box);
    }

    bool are_all_in_front_of(const AABB &p_object, const View &p_view) const {
        const auto test = [&](const AABB &p_box) { return is_behind(p_object, p_box, p_view); };
        return _all(test);
    }

    bool are_all_behind(const AABB &p_object, const View &p_view) const {
        const auto test = [&](const AABB &p_box) { return is_behind(p_box, p_object, p_view); };
        return _all(test);
    }
};

} // namespace gs_transparent_order

#endif // GS_TRANSPARENT_ORDER_H
