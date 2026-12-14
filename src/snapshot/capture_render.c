#include "snapshot/capture_render.h"

#include "d3d_state.h"
#include "runner.h"
#include "snapshot/capture_common.h"

#include <stdlib.h>
#include <string.h>

static bool capture_render_require_hooks(Renderer *renderer,
                                         CaptureInstancesError *error) {
  if (renderer->vtable->gpuGetBlendFactors == nullptr ||
      renderer->vtable->gpuGetBlendMode == nullptr ||
      renderer->vtable->gpuGetBlendEquation == nullptr ||
      renderer->vtable->gpuGetBlendEnable == nullptr ||
      renderer->vtable->gpuGetAlphaTestEnable == nullptr ||
      renderer->vtable->gpuGetAlphaTestRef == nullptr ||
      renderer->vtable->gpuGetColorWriteEnable == nullptr ||
      renderer->vtable->gpuGetFog == nullptr ||
      renderer->vtable->getDepthState == nullptr) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "RNDR capture requires the complete renderer render-state query "
        "hook set");
  }
  return true;
}

static bool capture_render_fill_object(Runner *runner, VssnapRndr *outRndr,
                                       CaptureInstancesError *error) {
  Renderer *renderer = runner->renderer;
  if (renderer == nullptr || renderer->vtable == nullptr) {
    return capture_common_error(error,
                                CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                                "RNDR capture requires a runner renderer");
  }
  if (!capture_render_require_hooks(renderer, error))
    return false;

  if (renderer->currentShader != -1) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "RNDR capture hard-fails while currentShader %d is active; shader "
        "restoration is out of scope",
        renderer->currentShader);
  }

  const char *d3dReason = nullptr;
  if (D3DState_hasNontrivial(renderer, &d3dReason)) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "RNDR capture hard-fails on nontrivial legacy D3D state: %s",
        d3dReason != nullptr ? d3dReason : "unnamed state");
  }

  memset(outRndr, 0, sizeof(*outRndr));
  outRndr->drawColor = renderer->drawColor;
  outRndr->drawAlpha = renderer->drawAlpha;
  outRndr->drawFont = renderer->drawFont;
  outRndr->drawHalign = renderer->drawHalign;
  outRndr->drawValign = renderer->drawValign;
  outRndr->circlePrecision = renderer->circlePrecision;
  for (uint32_t matrixIndex = 0; matrixIndex < VSSNAP_RNDR_MATRIX_COUNT;
       matrixIndex++) {
    memcpy(outRndr->gmlMatrices[matrixIndex],
           renderer->gmlMatrices[matrixIndex].m,
           sizeof(outRndr->gmlMatrices[matrixIndex]));
  }
  outRndr->currentShader = renderer->currentShader;
  outRndr->texFilter = renderer->texFilter ? 1u : 0u;
  outRndr->cameraCurrent = renderer->cameraCurrent;
  outRndr->drawDepth = renderer->drawDepth;
  outRndr->legacyTextureCoordinates =
      renderer->legacyTextureCoordinates ? 1u : 0u;

  BlendFactors factors = renderer->vtable->gpuGetBlendFactors(renderer);
  outRndr->blendEnable =
      renderer->vtable->gpuGetBlendEnable(renderer) ? 1u : 0u;
  outRndr->blendMode = renderer->vtable->gpuGetBlendMode(renderer);
  outRndr->blendSFactor = factors.src;
  outRndr->blendDFactor = factors.dst;
  outRndr->blendSFactorAlpha = factors.srcAlpha;
  outRndr->blendDFactorAlpha = factors.dstAlpha;
  outRndr->blendEquation = renderer->vtable->gpuGetBlendEquation(renderer);

  bool red = true;
  bool green = true;
  bool blue = true;
  bool alpha = true;
  renderer->vtable->gpuGetColorWriteEnable(renderer, &red, &green, &blue,
                                           &alpha);
  outRndr->colorWriteR = red ? 1u : 0u;
  outRndr->colorWriteG = green ? 1u : 0u;
  outRndr->colorWriteB = blue ? 1u : 0u;
  outRndr->colorWriteA = alpha ? 1u : 0u;

  outRndr->alphaTestEnable =
      renderer->vtable->gpuGetAlphaTestEnable(renderer) ? 1u : 0u;
  outRndr->alphaTestRef = renderer->vtable->gpuGetAlphaTestRef(renderer);

  bool fogEnable = false;
  uint32_t fogColor = 0;
  float fogStart = 0.0f;
  float fogEnd = 1.0f;
  renderer->vtable->gpuGetFog(renderer, &fogEnable, &fogColor, &fogStart,
                              &fogEnd);
  outRndr->fogEnable = fogEnable ? 1u : 0u;
  outRndr->fogColor = fogColor;
  outRndr->fogStart = fogStart;
  outRndr->fogEnd = fogEnd;

  bool depthTest = false;
  bool depthWrite = true;
  bool depthCull = false;
  renderer->vtable->getDepthState(renderer, &depthTest, &depthWrite,
                                  &depthCull);
  outRndr->depthTestEnable = depthTest ? 1u : 0u;
  outRndr->depthWriteEnable = depthWrite ? 1u : 0u;
  outRndr->depthCullEnable = depthCull ? 1u : 0u;

  const char *invalid = vssnap_rndr_validate_wire_shape(outRndr);
  if (invalid != nullptr) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "RNDR capture produced invalid wire shape: %s", invalid);
  }
  return true;
}

bool capture_render(Runner *runner, void *context, uint8_t **outBytes,
                    size_t *outLen, CaptureInstancesError *error) {
  (void)context;
  if (error != nullptr) {
    error->code = CAPTURE_INSTANCES_ERROR_NONE;
    error->message[0] = '\0';
  }
  if (outBytes != nullptr)
    *outBytes = nullptr;
  if (outLen != nullptr)
    *outLen = 0;
  if (runner == nullptr || outBytes == nullptr || outLen == nullptr) {
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                                "capture_render invalid argument");
  }

  VssnapRndr rndr;
  if (!capture_render_fill_object(runner, &rndr, error))
    return false;

  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  if (!vssnap_rndr_encode_wire(&rndr, &writer)) {
    vssnap_wire_writer_free(&writer);
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                                "RNDR wire encode failed");
  }
  return capture_common_finish_writer(&writer, outBytes, outLen, error, "RNDR");
}

static bool install_render_translate(const VssnapRndr *rndr,
                                     RendererRenderState *outState) {
  if (rndr == nullptr || outState == nullptr)
    return false;
  memset(outState, 0, sizeof(*outState));
  outState->drawColor = rndr->drawColor;
  outState->drawAlpha = rndr->drawAlpha;
  outState->drawFont = rndr->drawFont;
  outState->drawHalign = rndr->drawHalign;
  outState->drawValign = rndr->drawValign;
  outState->circlePrecision = rndr->circlePrecision;
  for (uint32_t matrixIndex = 0; matrixIndex < VSSNAP_RNDR_MATRIX_COUNT;
       matrixIndex++) {
    memcpy(outState->gmlMatrices[matrixIndex].m, rndr->gmlMatrices[matrixIndex],
           sizeof(outState->gmlMatrices[matrixIndex].m));
  }
  outState->currentShader = rndr->currentShader;
  outState->texFilter = rndr->texFilter != 0;
  outState->cameraCurrent = rndr->cameraCurrent;
  outState->drawDepth = rndr->drawDepth;
  outState->legacyTextureCoordinates = rndr->legacyTextureCoordinates != 0;
  outState->blendEnable = rndr->blendEnable != 0;
  outState->blendMode = rndr->blendMode;
  outState->blendSFactor = rndr->blendSFactor;
  outState->blendDFactor = rndr->blendDFactor;
  outState->blendSFactorAlpha = rndr->blendSFactorAlpha;
  outState->blendDFactorAlpha = rndr->blendDFactorAlpha;
  outState->blendEquation = rndr->blendEquation;
  outState->colorWriteR = rndr->colorWriteR != 0;
  outState->colorWriteG = rndr->colorWriteG != 0;
  outState->colorWriteB = rndr->colorWriteB != 0;
  outState->colorWriteA = rndr->colorWriteA != 0;
  outState->alphaTestEnable = rndr->alphaTestEnable != 0;
  outState->alphaTestRef = rndr->alphaTestRef;
  outState->fogEnable = rndr->fogEnable != 0;
  outState->fogColor = rndr->fogColor;
  outState->fogStart = rndr->fogStart;
  outState->fogEnd = rndr->fogEnd;
  outState->depthTestEnable = rndr->depthTestEnable != 0;
  outState->depthWriteEnable = rndr->depthWriteEnable != 0;
  outState->depthCullEnable = rndr->depthCullEnable != 0;
  return true;
}

bool install_render_state(Runner *runner, const SemanticSnapshot *snapshot,
                          void *context, CaptureInstancesError *error) {
  (void)context;
  if (error != nullptr) {
    error->code = CAPTURE_INSTANCES_ERROR_NONE;
    error->message[0] = '\0';
  }
  if (runner == nullptr || snapshot == nullptr) {
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                                "install_render_state invalid argument");
  }
  if (snapshot->rndrBytes == nullptr && snapshot->rndrLen == 0)
    return true;
  if (snapshot->rndrBytes == nullptr || snapshot->rndrLen == 0) {
    return capture_common_error(error,
                                CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                                "RNDR install byte coherence violation");
  }

  VssnapRndr *rndr = nullptr;
  const char *decodeReason = nullptr;
  if (!vssnap_rndr_decode_wire_ex(snapshot->rndrBytes, snapshot->rndrLen, &rndr,
                                  &decodeReason)) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_WIRE, "RNDR install decode failed: %s",
        decodeReason != nullptr ? decodeReason : "unknown");
  }

  bool ok = false;
  const char *invalid = vssnap_rndr_validate_wire_shape(rndr);
  if (invalid != nullptr) {
    capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "RNDR install invalid wire shape: %s", invalid);
    goto done;
  }

  VssnapWireWriter canonicalWriter;
  vssnap_wire_writer_init(&canonicalWriter);
  if (!vssnap_rndr_encode_wire(rndr, &canonicalWriter) ||
      canonicalWriter.len != snapshot->rndrLen ||
      memcmp(canonicalWriter.bytes, snapshot->rndrBytes, snapshot->rndrLen) !=
          0) {
    vssnap_wire_writer_free(&canonicalWriter);
    capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "RNDR install bytes are not canonical");
    goto done;
  }
  vssnap_wire_writer_free(&canonicalWriter);

  if (rndr->currentShader != -1) {
    capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "RNDR install hard-fails currentShader %d; shader restoration is "
        "out of scope",
        rndr->currentShader);
    goto done;
  }
  if (rndr->drawDepth != 0.0f) {
    capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "RNDR install rejects nonzero legacy drawDepth %g",
                         (double)rndr->drawDepth);
    goto done;
  }
  if (rndr->legacyTextureCoordinates != 0) {
    capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "RNDR install rejects legacy texture coordinate mode");
    goto done;
  }

  Renderer *renderer = runner->renderer;
  if (renderer == nullptr || renderer->vtable == nullptr ||
      renderer->vtable->restoreRenderState == nullptr) {
    capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "RNDR install requires renderer restoreRenderState hook");
    goto done;
  }

  RendererRenderState state;
  if (!install_render_translate(rndr, &state)) {
    capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                         "RNDR install translation failed");
    goto done;
  }
  const char *backendError = nullptr;
  if (!renderer->vtable->restoreRenderState(renderer, &state, &backendError)) {
    if (backendError != nullptr && backendError[0] != '\0') {
      capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "RNDR backend restore failed: %s", backendError);
    } else {
      capture_common_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "RNDR backend restore failed without a named diagnostic");
    }
    goto done;
  }
  ok = true;

done:
  vssnap_rndr_free(rndr);
  return ok;
}
