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
// that contains itself cannot make it run on. r_object_type becomes true for a
// container typed for objects, such as Array[Resource], also when it is empty.
inline Error find_object_in_variant(const Variant &p_value, bool &r_object_type, int p_depth = 0) {
    if (p_depth > Variant::MAX_RECURSION_DEPTH) {
        return ERR_OUT_OF_MEMORY;
    }
    switch (p_value.get_type()) {
        case Variant::OBJECT:
            // encode_variant() writes null for an object that is null or was freed.
            return p_value.get_validated_object() == nullptr ? OK : ERR_UNAUTHORIZED;
        case Variant::ARRAY: {
            const Array array = p_value;
            r_object_type = r_object_type || array.get_typed_builtin() == Variant::OBJECT;
            for (int i = 0; i < array.size(); i++) {
                const Error err = find_object_in_variant(array[i], r_object_type, p_depth + 1);
                if (err != OK) {
                    return err;
                }
            }
            return OK;
        }
        case Variant::DICTIONARY: {
            const Dictionary dictionary = p_value;
            r_object_type = r_object_type || dictionary.get_typed_key_builtin() == Variant::OBJECT ||
                    dictionary.get_typed_value_builtin() == Variant::OBJECT;
            for (const KeyValue<Variant, Variant> &E : dictionary) {
                Error err = find_object_in_variant(E.key, r_object_type, p_depth + 1);
                if (err == OK) {
                    err = find_object_in_variant(E.value, r_object_type, p_depth + 1);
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
    bool object_type = false;
    const Error err = find_object_in_variant(p_value, object_type);
    ERR_FAIL_COND_V_MSG(err == ERR_UNAUTHORIZED, err,
            vformat("Cannot save %s: it contains an object. Scene files store plain values only. Store a resource path instead.", p_what));
    ERR_FAIL_COND_V_MSG(err != OK, err, vformat("Cannot save %s: it is nested too deeply.", p_what));
    // The reader cannot restore the class, so the container would come back changed.
    ERR_FAIL_COND_V_MSG(object_type, ERR_UNAUTHORIZED,
            vformat("Cannot save %s: it contains an array or dictionary that is typed for objects. Use one without a type, or store resource paths as strings.", p_what));
    return OK;
}

// decode_variant() without objects. No class named in the file is instantiated.
[[nodiscard]] inline Error decode_scene_variant(Variant &r_value, const uint8_t *p_buffer, int p_size, const char *p_what) {
    Variant value;
    bool object_type = false;
    Error err = decode_variant(value, p_buffer, p_size, nullptr, false);
    if (err == OK) {
        // An object ID still decodes, to an inert EncodedObjectAsID. No writer stores one.
        err = find_object_in_variant(value, object_type);
    }
    ERR_FAIL_COND_V_MSG(err == ERR_UNAUTHORIZED, err,
            vformat("%s contains an object. Objects in scene files are refused because they can run code. Nothing was loaded.", p_what));
    if (err != OK) {
        return err;
    }
    if (object_type) {
        // Older versions saved these. Holding no object they are harmless, so the scene still loads.
        WARN_PRINT(vformat("%s contains an array or dictionary that is typed for objects. Its object type is lost. Replace it before you save again: use one without a type, or store resource paths as strings.", p_what));
    }
    r_value = value;
    return OK;
}

} // namespace GaussianSplatting

#endif // SCENE_VARIANT_GUARD_H
