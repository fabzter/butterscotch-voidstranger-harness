#include "d3d_state.h"

#include "stb_ds.h"

static bool d3d_reason(const char** outReason, const char* reason) {
    if (outReason != nullptr) *outReason = reason;
    return true;
}

bool D3DState_hasNontrivial(const Renderer* renderer, const char** outReason) {
    if (outReason != nullptr) *outReason = nullptr;
    if (renderer == nullptr) return false;
    if (renderer->drawDepth != 0.0f) return d3d_reason(outReason, "d3d drawDepth nonzero");

    const D3DState* state = renderer->d3d;
    if (state == nullptr) return false;
    if (state->mode) return d3d_reason(outReason, "d3d mode active");
    if (state->hidden) return d3d_reason(outReason, "d3d hidden differs from default");
    if (!state->write) return d3d_reason(outReason, "d3d write differs from default");
    if (state->cull) return d3d_reason(outReason, "d3d cull differs from default");
    if (!state->perspective) return d3d_reason(outReason, "d3d perspective differs from default");

    // The append/reuse model pool shape is itself observable: even an empty
    // live slot or a freed tombstone changes the id returned by the next
    // d3d_model_create. Preserve that shape as nontrivial state, while keeping
    // the more specific recording/payload diagnostics below when they apply.
    if (arrlen(state->models) > 0) {
        for (ptrdiff_t i = 0; i < arrlen(state->models); i++) {
            const D3DModel* model = &state->models[i];
            if (model->recording) return d3d_reason(outReason, "d3d model recording active");
            if (!model->freed && arrlen(model->primitives) != 0) {
                return d3d_reason(outReason, "d3d model primitive payload active");
            }
        }
        return d3d_reason(outReason, "d3d model pool shape nonempty");
    }
    return false;
}
