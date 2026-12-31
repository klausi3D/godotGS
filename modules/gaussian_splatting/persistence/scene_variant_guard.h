#ifndef SCENE_VARIANT_GUARD_H
#define SCENE_VARIANT_GUARD_H

#include "core/error/error_macros.h"
#include "core/io/marshalls.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"
#include "core/variant/variant.h"

namespace GaussianSplatting {

// Scene (.gsf) and incremental (.gsif) files hold data only. Rebuilding an object
// from a file can run code: Godot sets the stored properties, a script included.
// Files may come from other people, so the readers refuse objects, and the writers
// refuse them too: a file that its own reader rejects would be a lost scene.

// OK, ERR_UNAUTHORIZED for a live object at any depth, or ERR_OUT_OF_MEMORY for
// nesting that encode_variant() rejects as well. Stops at the first hit, so a value
// that contains itself cannot make it run on.
inline Error find_object_in_variant(const Variant &p_value, int p_depth = 0) {
    if (p_depth > Variant::MAX_RECURSION_DEPTH) {
        return ERR_OUT_OF_MEMORY;
    }
    switch (p_value.get_type()) {
        case Variant::OBJECT:
            // encode_variant() writes null for an object that is null or was freed.
            return p_value.get_validated_object() == nullptr ? OK : ERR_UNAUTHORIZED;
        case Variant::ARRAY: {
            const Array array = p_value;
            for (int i = 0; i < array.size(); i++) {
                const Error err = find_object_in_variant(array[i], p_depth + 1);
                if (err != OK) {
                    return err;
                }
            }
            return OK;
        }
        case Variant::DICTIONARY: {
            const Dictionary dictionary = p_value;
            for (const KeyValue<Variant, Variant> &E : dictionary) {
                Error err = find_object_in_variant(E.key, p_depth + 1);
                if (err == OK) {
                    err = find_object_in_variant(E.value, p_depth + 1);
                }
                if (err != OK) {
                    return err;
                }
            }
            return OK;
        }
        default:
            return OK;
    }
}

// Call before encoding. p_what names the value in the message.
[[nodiscard]] inline Error check_scene_variant_for_save(const Variant &p_value, const char *p_what) {
    const Error err = find_object_in_variant(p_value);
    ERR_FAIL_COND_V_MSG(err == ERR_UNAUTHORIZED, err,
            vformat("Cannot save %s: it contains an object. Scene files store plain values only. Store a resource path instead.", p_what));
    ERR_FAIL_COND_V_MSG(err != OK, err, vformat("Cannot save %s: it is nested too deeply.", p_what));
    return OK;
}

// decode_variant() without objects. No class named in the file is instantiated.
[[nodiscard]] inline Error decode_scene_variant(Variant &r_value, const uint8_t *p_buffer, int p_size, const char *p_what) {
    Variant value;
    Error err = decode_variant(value, p_buffer, p_size, nullptr, false);
    if (err == OK) {
        // An object ID still decodes, to an inert EncodedObjectAsID. No writer stores one.
        err = find_object_in_variant(value);
    }
    ERR_FAIL_COND_V_MSG(err == ERR_UNAUTHORIZED, err,
            vformat("%s contains an object. Objects in scene files are refused because they can run code. Nothing was loaded.", p_what));
    if (err != OK) {
        return err;
    }
    r_value = value;
    return OK;
}

} // namespace GaussianSplatting

#endif // SCENE_VARIANT_GUARD_H
