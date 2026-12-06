#ifndef _BS_SNAPSHOT_GRAPH_INTERNAL_H_
#define _BS_SNAPSHOT_GRAPH_INTERNAL_H_

#include "snapshot/graph.h"

#include "gml_array.h"
#include "gml_method.h"
#include "instance.h"
#include "vm.h"

#include <string.h>

// Shared internal validation helpers for the layer-2 Runner*/engine-object adapter.

static inline bool graph_valid_gml_stack_type(uint8_t type) {
    return type == GML_TYPE_DOUBLE || type == GML_TYPE_FLOAT || type == GML_TYPE_INT32 ||
        type == GML_TYPE_INT64 || type == GML_TYPE_BOOL || type == GML_TYPE_VARIABLE ||
        type == GML_TYPE_STRING || type == GML_TYPE_INT16;
}

static inline bool graph_type_can_own_reference(uint8_t type) {
    return type == RVALUE_STRING || type == RVALUE_ARRAY || type == RVALUE_METHOD || type == RVALUE_STRUCT;
}

static inline bool graph_valid_rvalue_metadata(uint8_t type, uint8_t ownsReference, uint8_t gmlStackType, uint8_t assetRefType) {
    if (type > RVALUE_ASSETREF || ownsReference > 1 || !graph_valid_gml_stack_type(gmlStackType) ||
        assetRefType > ASSET_TYPE_PARTICLESYSTEMINSTANCE) {
        return false;
    }
    // ASSET_TYPE_INSTANCE is explicitly legal on RVALUE_INT32; every other asset tag is meaningless there.
    if (type == RVALUE_INT32) {
        if (assetRefType != 0 && assetRefType != ASSET_TYPE_INSTANCE) return false;
    } else if (type != RVALUE_ASSETREF && assetRefType != 0) {
        return false;
    }
    if (ownsReference != 0 && !graph_type_can_own_reference(type)) return false;
    return true;
}

static inline uint8_t graph_wire_type_from_engine(uint8_t type) {
    return type;
}

static inline uint8_t graph_ref_kind_for_type(uint8_t type) {
    switch (type) {
        case RVALUE_ARRAY: return VSSNAP_GRAPH_REF_ARRAY;
        case RVALUE_METHOD: return VSSNAP_GRAPH_REF_METHOD;
        case RVALUE_STRUCT: return VSSNAP_GRAPH_REF_STRUCT;
        default: return VSSNAP_GRAPH_REF_NULL;
    }
}

static inline bool graph_is_struct_object(const Instance* inst) {
    return inst != nullptr && inst->objectIndex == STRUCT_OBJECT_INDEX;
}

static inline bool graph_validate_utf8_bytes(const char* bytes, size_t len) {
    const uint8_t* p = (const uint8_t*) bytes;
    size_t i = 0;
    while (len > i) {
        uint8_t c = p[i];
        if (c < 0x80) {
            if (c == 0) return false;
            i++;
            continue;
        }
        size_t need = 0;
        uint32_t codepoint = 0;
        uint32_t minimum = 0;
        if ((c & 0xe0) == 0xc0) {
            need = 1;
            codepoint = c & 0x1f;
            minimum = 0x80;
        } else if ((c & 0xf0) == 0xe0) {
            need = 2;
            codepoint = c & 0x0f;
            minimum = 0x800;
        } else if ((c & 0xf8) == 0xf0) {
            need = 3;
            codepoint = c & 0x07;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (need > len - i - 1) return false;
        for (size_t j = 1; need >= j; j++) {
            uint8_t cc = p[i + j];
            if ((cc & 0xc0) != 0x80) return false;
            codepoint = (codepoint << 6) | (uint32_t) (cc & 0x3f);
        }
        if (minimum > codepoint || codepoint > 0x10ffff || (0xd800 <= codepoint && codepoint <= 0xdfff)) return false;
        i += need + 1;
    }
    return true;
}

static inline bool graph_validate_c_string(const char* string) {
    return string != nullptr && graph_validate_utf8_bytes(string, strlen(string));
}

#endif /* _BS_SNAPSHOT_GRAPH_INTERNAL_H_ */
