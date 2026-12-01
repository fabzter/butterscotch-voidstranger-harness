#ifndef _BS_RUNNER_MOUSE_MAPPING_H_
#define _BS_RUNNER_MOUSE_MAPPING_H_

// Shared, side-effect-free mouse room-coordinate mapping. This header expects
// the full Runner definition and is intentionally included by runner.c and the
// input-recording layer so both live GML reads and capture-time serialization
// use exactly the same projection logic without depending on a cached result.
#include "runner.h"

static inline const GMLCamera* RunnerMouseMapping_getCameraById(const Runner* runner, int32_t id) {
    const GMLCamera* camera;
    if (0 > id) return nullptr;
    else if (MAX_DEFAULT_ROOM_CAMERAS > id) camera = &runner->defaultCameras[id];
    else if (MAX_CAMERAS > id) camera = &runner->userCameras[id - MAX_DEFAULT_ROOM_CAMERAS];
    else if (id == SURFACE_CAMERA) camera = &runner->surfaceCamera;
    else if (id == GUI_CAMERA) camera = &runner->guiCamera;
    else return nullptr;
    if (!camera->allocated) return nullptr;
    return camera;
}

static inline const GMLCamera* RunnerMouseMapping_getCameraForView(const Runner* runner, int32_t viewIndex) {
    if (0 > viewIndex || viewIndex >= MAX_VIEWS) return nullptr;
    return RunnerMouseMapping_getCameraById(runner, runner->views[viewIndex].cameraId);
}

static inline void RunnerMouseMapping_computeViewDisplayScale(const Runner* runner, int32_t gameW, int32_t gameH, float* outScaleX, float* outScaleY) {
    *outScaleX = 1.0f;
    *outScaleY = 1.0f;

    bool viewsEnabled = runner->viewsEnabled;
    if (viewsEnabled) {
        int32_t minLeft = INT32_MAX, minTop = INT32_MAX;
        int32_t maxRight = INT32_MIN, maxBottom = INT32_MIN;
        repeat(MAX_VIEWS, vi) {
            const RuntimeView* view = &runner->views[vi];
            if (!view->enabled) continue;
            if (minLeft > view->portX) minLeft = view->portX;
            if (minTop > view->portY) minTop = view->portY;
            int32_t right = view->portX + view->portWidth;
            int32_t bottom = view->portY + view->portHeight;
            if (right > maxRight) maxRight = right;
            if (bottom > maxBottom) maxBottom = bottom;
        }
        if (maxRight > minLeft && maxBottom > minTop) {
            *outScaleX = (float) gameW / (float) (maxRight - minLeft);
            *outScaleY = (float) gameH / (float) (maxBottom - minTop);
        }
    }
}

// Widescreen hack: widen one view axis from baseSize to surfaceSize while keeping the same pixels-per-world scale,
// growing the visible area symmetrically about the view center.
static inline void RunnerMouseMapping_expandViewAxis(int32_t pos, int32_t size, int32_t surfaceSize, int32_t baseSize, int32_t* outPos, int32_t* outSize) {
    if (surfaceSize <= baseSize || baseSize <= 0) {
        *outPos = pos;
        *outSize = size;
        return;
    }
    int32_t center = pos + size / 2;
    *outSize = (int32_t) ((int64_t) size * surfaceSize / baseSize);
    *outPos = center - *outSize / 2;
}

// Compute the current room-space mouse position without mutating mouse->roomX/Y.
// Returns false only for invalid arguments; all valid runner states produce output.
static inline bool RunnerMouseMapping_computeRoomPosition(const Runner* runner, const RunnerMouseState* mouse, GMLReal* outX, GMLReal* outY) {
    if (runner == nullptr || mouse == nullptr || outX == nullptr || outY == nullptr) return false;

    double fboX = mouse->screenX;
    double fboY = mouse->screenY;

    if (runner->currentRoom == nullptr) {
        *outX = (GMLReal) fboX;
        *outY = (GMLReal) fboY;
        return true;
    }

    int32_t gameW = runner->renderGameW > 0 ? runner->renderGameW : runner->currentRoom->width;
    int32_t gameH = runner->renderGameH > 0 ? runner->renderGameH : runner->currentRoom->height;

    // The renderer scales every view port from app-surface space into FBO space by this factor (see Runner_drawViews).
    // The cursor (fboX/fboY) is already in FBO space, so the port rects we compare/divide by must be scaled the same way,
    // otherwise the mapping is wrong whenever displayScale != 1 (e.g. the widescreen hack widens the FBO but not the ports).
    float displayScaleX, displayScaleY;
    RunnerMouseMapping_computeViewDisplayScale(runner, gameW, gameH, &displayScaleX, &displayScaleY);

    // Native runner rule (GR_Window_Views_Convert): count enabled views that render directly to screen (view_surface_id == -1).
    // If any exist, map via the one whose port contains the cursor (or fall through to the last one tried).
    // If ALL enabled views have a surface bound, use room-space mapping, since the game is manually compositing those surfaces onto the window.
    bool viewsEnabled = runner->viewsEnabled;
    int32_t screenViewCount = 0;
    int32_t pickedViewIndex = -1;
    int32_t lastScreenViewIndex = -1;
    if (viewsEnabled) {
        repeat(MAX_VIEWS, vi) {
            const RuntimeView* v = &runner->views[vi];
            if (!v->enabled || v->surfaceId != -1) continue;
            screenViewCount++;
            lastScreenViewIndex = (int32_t) vi;
            int32_t portX = (int32_t) ((float) v->portX * displayScaleX + 0.5f);
            int32_t portY = (int32_t) ((float) v->portY * displayScaleY + 0.5f);
            int32_t portW = (int32_t) ((float) v->portWidth * displayScaleX + 0.5f);
            int32_t portH = (int32_t) ((float) v->portHeight * displayScaleY + 0.5f);
            if (fboX >= portX && fboX < portX + portW && fboY >= portY && fboY < portY + portH) {
                pickedViewIndex = (int32_t) vi;
                break;
            }
        }
        if (pickedViewIndex < 0) pickedViewIndex = lastScreenViewIndex;
    }

    // The port (screen rect) stays on the view, but the world rect comes from the view's assigned camera (it scrolls as the camera follows its target).
    const RuntimeView* pickedView = (pickedViewIndex >= 0) ? &runner->views[pickedViewIndex] : nullptr;
    const GMLCamera* pickedCamera = (pickedViewIndex >= 0) ? RunnerMouseMapping_getCameraForView(runner, pickedViewIndex) : nullptr;

    if (pickedView != nullptr && pickedCamera != nullptr && pickedView->portWidth > 0 && pickedView->portHeight > 0 && pickedCamera->viewWidth > 0 && pickedCamera->viewHeight > 0) {
        // Apply the SAME widescreen view expansion the renderer uses in Runner_drawViews, so the inverse mapping matches the pixels actually drawn.
        int32_t widescreenBaseW = gameW - runner->widescreenExtraWidth;
        int32_t widescreenBaseH = gameH - runner->widescreenExtraHeight;
        int32_t viewX, viewY, viewW, viewH;
        RunnerMouseMapping_expandViewAxis(pickedCamera->viewX, pickedCamera->viewWidth, gameW, widescreenBaseW, &viewX, &viewW);
        RunnerMouseMapping_expandViewAxis(pickedCamera->viewY, pickedCamera->viewHeight, gameH, widescreenBaseH, &viewY, &viewH);

        // Scale the picked view's port into FBO space exactly as Runner_drawViews does.
        int32_t portX = (int32_t) ((float) pickedView->portX * displayScaleX + 0.5f);
        int32_t portY = (int32_t) ((float) pickedView->portY * displayScaleY + 0.5f);
        int32_t portW = (int32_t) ((float) pickedView->portWidth * displayScaleX + 0.5f);
        int32_t portH = (int32_t) ((float) pickedView->portHeight * displayScaleY + 0.5f);

        // Map the cursor through the inverse of the view's world->clip projection (the same matrix the renderer draws with): cursor -> NDC within the port -> world.
        Matrix4f worldToClip, clipToWorld;
        Matrix4f_viewProjection(&worldToClip, (float) viewX, (float) viewY, (float) viewW, (float) viewH, pickedCamera->viewAngle);
        Matrix4f_inverse(&clipToWorld, &worldToClip);

        float ndcX = (float) ((fboX - portX) / portW) * 2.0f - 1.0f;
        float ndcY = 1.0f - (float) ((fboY - portY) / portH) * 2.0f;
        float worldX, worldY;
        Matrix4f_transformPoint(&clipToWorld, ndcX, ndcY, &worldX, &worldY);
        *outX = (GMLReal) worldX;
        *outY = (GMLReal) worldY;
    } else if (viewsEnabled && screenViewCount == 0) {
        // No enabled view renders to screen (all redirect to surfaces). Mouse is in room space.
        *outX = (GMLReal) (mouse->normalizedX * runner->currentRoom->width);
        *outY = (GMLReal) (mouse->normalizedY * runner->currentRoom->height);
    } else {
        // No views enabled: the renderer maps the FBO directly to world, shifted by the widescreen origin offset (matches the fullscreen path in Runner_drawViews).
        *outX = (GMLReal) (fboX - runner->widescreenExtraWidth / 2);
        *outY = (GMLReal) (fboY - runner->widescreenExtraHeight / 2);
    }

    return true;
}

#endif /* _BS_RUNNER_MOUSE_MAPPING_H_ */
