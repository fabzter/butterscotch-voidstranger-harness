#ifndef _BS_D3D_STATE_H_
#define _BS_D3D_STATE_H_

#include "common.h"
#include "renderer.h"

#include <stdbool.h>
#include <stdint.h>

/* Legacy unlit 3D state shared by vm_builtins and snapshot capture. Models
 * retain primitive boundaries because strips and fans cannot be concatenated.
 * Normal-bearing vertex APIs accept normals but deliberately render unlit. */
typedef struct {
    float x, y, z, u, v, alpha;
    uint32_t colour;
} D3DVertex;

typedef struct {
    int32_t kind;
    D3DVertex* vertices;
} D3DPrimitive;

typedef struct {
    bool freed, recording;
    D3DPrimitive* primitives;
} D3DModel;

typedef struct D3DState {
    bool mode, hidden, write, cull, perspective;
    D3DModel* models;
} D3DState;

/* True when any observable legacy-D3D state differs from the lazy defaults
 * (write=true, perspective=true, all other booleans false, drawDepth=0 and no
 * model payload). When non-null, outReason receives a static named reason. */
bool D3DState_hasNontrivial(const Renderer* renderer, const char** outReason);

#endif /* _BS_D3D_STATE_H_ */
