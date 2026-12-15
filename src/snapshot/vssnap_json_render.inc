/* Included once by vssnap_json.c; not a standalone translation unit. */

static void write_room_rebind(JsonOut* json, const VssnapRoomRebind* rebind) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_BOOL(json, &first, "present", rebind->present);
    JFIELD_I32(json, &first, "room_index", rebind->roomIndex);
    JFIELD_U32(json, &first, "layer_id", rebind->layerId);
    JFIELD_U32(json, &first, "element_index", rebind->elementIndex);
    jo_char(json, '}');
}

static void write_room_view(JsonOut* json, const VssnapRoomView* view) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_BOOL(json, &first, "enabled", view->enabled);
    JFIELD_I32(json, &first, "port_x", view->portX);
    JFIELD_I32(json, &first, "port_y", view->portY);
    JFIELD_I32(json, &first, "port_width", view->portWidth);
    JFIELD_I32(json, &first, "port_height", view->portHeight);
    JFIELD_I32(json, &first, "camera_id", view->cameraId);
    JFIELD_I32(json, &first, "surface_id", view->surfaceId);
    jo_char(json, '}');
}

static void write_room_camera(JsonOut* json, const VssnapRoomCamera* camera) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_BOOL(json, &first, "allocated", camera->allocated);
    JFIELD_F32(json, &first, "view_x", camera->viewX);
    JFIELD_F32(json, &first, "view_y", camera->viewY);
    JFIELD_I32(json, &first, "view_width", camera->viewWidth);
    JFIELD_I32(json, &first, "view_height", camera->viewHeight);
    JFIELD_U32(json, &first, "border_x", camera->borderX);
    JFIELD_U32(json, &first, "border_y", camera->borderY);
    JFIELD_I32(json, &first, "speed_x", camera->speedX);
    JFIELD_I32(json, &first, "speed_y", camera->speedY);
    JFIELD_I32(json, &first, "object_id", camera->objectId);
    JFIELD_F32(json, &first, "view_angle", camera->viewAngle);
    jo_key(json, &first, "view_matrix");
    write_f32_array(json, camera->viewMatrix, 16);
    jo_key(json, &first, "projection_matrix");
    write_f32_array(json, camera->projectionMatrix, 16);
    jo_char(json, '}');
}

static void write_room_background(JsonOut* json, const VssnapRoomBackground* background) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_BOOL(json, &first, "visible", background->visible);
    JFIELD_BOOL(json, &first, "foreground", background->foreground);
    JFIELD_I32(json, &first, "background_index", background->backgroundIndex);
    JFIELD_F32(json, &first, "x", background->x);
    JFIELD_F32(json, &first, "y", background->y);
    JFIELD_BOOL(json, &first, "tile_x", background->tileX);
    JFIELD_BOOL(json, &first, "tile_y", background->tileY);
    JFIELD_F32(json, &first, "speed_x", background->speedX);
    JFIELD_F32(json, &first, "speed_y", background->speedY);
    JFIELD_F32(json, &first, "x_scale", background->xScale);
    JFIELD_F32(json, &first, "y_scale", background->yScale);
    JFIELD_BOOL(json, &first, "stretch", background->stretch);
    JFIELD_F32(json, &first, "alpha", background->alpha);
    jo_char(json, '}');
}

static void write_room_tile_layer(JsonOut* json, const VssnapRoomTileLayer* layer) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_I32(json, &first, "depth", layer->depth);
    JFIELD_BOOL(json, &first, "visible", layer->visible);
    JFIELD_F32(json, &first, "offset_x", layer->offsetX);
    JFIELD_F32(json, &first, "offset_y", layer->offsetY);
    jo_char(json, '}');
}

static void write_room_background_element(JsonOut* json, const VssnapRoomBackgroundElement* element) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_I32(json, &first, "sprite_index", element->spriteIndex);
    JFIELD_BOOL(json, &first, "visible", element->visible);
    JFIELD_BOOL(json, &first, "h_tiled", element->hTiled);
    JFIELD_BOOL(json, &first, "v_tiled", element->vTiled);
    JFIELD_BOOL(json, &first, "stretch", element->stretch);
    JFIELD_F32(json, &first, "x_scale", element->xScale);
    JFIELD_F32(json, &first, "y_scale", element->yScale);
    JFIELD_U32(json, &first, "blend", element->blend);
    JFIELD_F32(json, &first, "alpha", element->alpha);
    JFIELD_F32(json, &first, "x_offset", element->xOffset);
    JFIELD_F32(json, &first, "y_offset", element->yOffset);
    JFIELD_I32(json, &first, "image_index", element->imageIndex);
    jo_char(json, '}');
}

static void write_room_sprite_element(JsonOut* json, const VssnapRoomSpriteElement* element) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "name_kind", element->nameKind);
    jo_key(json, &first, "name_rebind");
    write_room_rebind(json, &element->nameRebind);
    JFIELD_I32(json, &first, "sprite_index", element->spriteIndex);
    JFIELD_I32(json, &first, "x", element->x);
    JFIELD_I32(json, &first, "y", element->y);
    JFIELD_F32(json, &first, "scale_x", element->scaleX);
    JFIELD_F32(json, &first, "scale_y", element->scaleY);
    JFIELD_U32(json, &first, "color", element->color);
    JFIELD_F32(json, &first, "animation_speed", element->animationSpeed);
    JFIELD_U32(json, &first, "animation_speed_type", element->animationSpeedType);
    JFIELD_F32(json, &first, "frame_index", element->frameIndex);
    JFIELD_F32(json, &first, "rotation", element->rotation);
    jo_char(json, '}');
}

static void write_room_tile(JsonOut* json, const VssnapRoomTile* tile) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_I32(json, &first, "x", tile->x);
    JFIELD_I32(json, &first, "y", tile->y);
    JFIELD_BOOL(json, &first, "use_sprite_definition", tile->useSpriteDefinition);
    JFIELD_I32(json, &first, "background_definition", tile->backgroundDefinition);
    JFIELD_I32(json, &first, "source_x", tile->sourceX);
    JFIELD_I32(json, &first, "source_y", tile->sourceY);
    JFIELD_U32(json, &first, "width", tile->width);
    JFIELD_U32(json, &first, "height", tile->height);
    JFIELD_I32(json, &first, "tile_depth", tile->tileDepth);
    JFIELD_U32(json, &first, "instance_id", tile->instanceID);
    JFIELD_F32(json, &first, "scale_x", tile->scaleX);
    JFIELD_F32(json, &first, "scale_y", tile->scaleY);
    JFIELD_U32(json, &first, "color", tile->color);
    JFIELD_F32(json, &first, "alpha", tile->alpha);
    jo_char(json, '}');
}

static void write_room_tilemap(JsonOut* json, const VssnapRoomTilemapData* tilemap) {
    bool first = true;
    jo_char(json, '{');
    jo_key(json, &first, "rebind");
    write_room_rebind(json, &tilemap->rebind);
    JFIELD_I32(json, &first, "background_index", tilemap->backgroundIndex);
    JFIELD_U32(json, &first, "tiles_x", tilemap->tilesX);
    JFIELD_U32(json, &first, "tiles_y", tilemap->tilesY);
    JFIELD_U64(json, &first, "cell_count", tilemap->cellCount);
    jo_key(json, &first, "tile_data");
    write_u32_array(json, tilemap->tileData, tilemap->cellCount);
    jo_char(json, '}');
}

static void write_room_element(JsonOut* json, const VssnapRoomElement* element) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "id", element->id);
    JFIELD_U32(json, &first, "type", element->type);
    JFIELD_BOOL(json, &first, "visible", element->visible);
    JFIELD_F32(json, &first, "alpha", element->alpha);
    JFIELD_U32(json, &first, "blend", element->blend);
    JFIELD_BOOL(json, &first, "background_present", element->backgroundPresent);
    if (element->backgroundPresent) {
        jo_key(json, &first, "background");
        write_room_background_element(json, &element->background);
    }
    JFIELD_BOOL(json, &first, "sprite_present", element->spritePresent);
    if (element->spritePresent) {
        jo_key(json, &first, "sprite");
        write_room_sprite_element(json, &element->sprite);
    }
    JFIELD_BOOL(json, &first, "tile_present", element->tilePresent);
    JFIELD_U32(json, &first, "tile_provenance", element->tileProvenance);
    jo_key(json, &first, "tile_rebind");
    write_room_rebind(json, &element->tileRebind);
    if (element->tilePresent) {
        jo_key(json, &first, "tile");
        write_room_tile(json, &element->tile);
    }
    JFIELD_BOOL(json, &first, "tilemap_present", element->tilemapPresent);
    if (element->tilemapPresent) {
        jo_key(json, &first, "tilemap");
        write_room_tilemap(json, &element->tilemap);
    }
    JFIELD_I32(json, &first, "instance_id", element->instanceId);
    JFIELD_BOOL(json, &first, "instance_live", element->instanceLive);
    jo_char(json, '}');
}

static void write_room_runtime_layer(JsonOut* json, const VssnapRoomRuntimeLayer* layer) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "id", layer->id);
    JFIELD_I32(json, &first, "depth", layer->depth);
    JFIELD_U32(json, &first, "draw_order", layer->drawOrder);
    JFIELD_BOOL(json, &first, "automatic_depth", layer->automaticDepth);
    JFIELD_BOOL(json, &first, "visible", layer->visible);
    JFIELD_F32(json, &first, "x_offset", layer->xOffset);
    JFIELD_F32(json, &first, "y_offset", layer->yOffset);
    JFIELD_F32(json, &first, "h_speed", layer->hSpeed);
    JFIELD_F32(json, &first, "v_speed", layer->vSpeed);
    JFIELD_BOOL(json, &first, "dynamic", layer->dynamic);
    JFIELD_U32(json, &first, "dynamic_name_length", layer->dynamicNameLength);
    if (layer->dynamicName != NULL) JFIELD_STR(json, &first, "dynamic_name", layer->dynamicName);
    JFIELD_I32(json, &first, "begin_script", layer->beginScript);
    JFIELD_I32(json, &first, "end_script", layer->endScript);
    JFIELD_I32(json, &first, "shader_index", layer->shaderIndex);
    JFIELD_U32(json, &first, "element_count", layer->elementCount);
    jo_key(json, &first, "elements");
    jo_char(json, '[');
    for (uint32_t i = 0; i < layer->elementCount; i++) {
        if (i != 0) jo_char(json, ',');
        write_room_element(json, &layer->elements[i]);
    }
    jo_char(json, ']');
    jo_char(json, '}');
}

static void write_room_fixed_arrays(JsonOut* json, bool* first,
                                    const VssnapRoomView views[VSSNAP_ROOM_VIEW_COUNT],
                                    const VssnapRoomBackground backgrounds[VSSNAP_ROOM_BACKGROUND_COUNT],
                                    const VssnapRoomCamera defaultCameras[VSSNAP_ROOM_DEFAULT_CAMERA_COUNT]) {
    jo_key(json, first, "views");
    jo_char(json, '[');
    for (uint32_t i = 0; i < VSSNAP_ROOM_VIEW_COUNT; i++) {
        if (i != 0) jo_char(json, ',');
        write_room_view(json, &views[i]);
    }
    jo_char(json, ']');
    jo_key(json, first, "backgrounds");
    jo_char(json, '[');
    for (uint32_t i = 0; i < VSSNAP_ROOM_BACKGROUND_COUNT; i++) {
        if (i != 0) jo_char(json, ',');
        write_room_background(json, &backgrounds[i]);
    }
    jo_char(json, ']');
    jo_key(json, first, "default_cameras");
    jo_char(json, '[');
    for (uint32_t i = 0; i < VSSNAP_ROOM_DEFAULT_CAMERA_COUNT; i++) {
        if (i != 0) jo_char(json, ',');
        write_room_camera(json, &defaultCameras[i]);
    }
    jo_char(json, ']');
}

static void write_room_saved_state(JsonOut* json, const VssnapRoomSavedState* state) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "room_index", state->roomIndex);
    JFIELD_U32(json, &first, "background_color", state->backgroundColor);
    JFIELD_BOOL(json, &first, "draw_background_color", state->drawBackgroundColor);
    JFIELD_BOOL(json, &first, "views_enabled", state->viewsEnabled);
    JFIELD_U32(json, &first, "tile_layer_count", state->tileLayerCount);
    jo_key(json, &first, "tile_layers");
    jo_char(json, '[');
    for (uint32_t i = 0; i < state->tileLayerCount; i++) {
        if (i != 0) jo_char(json, ',');
        write_room_tile_layer(json, &state->tileLayers[i]);
    }
    jo_char(json, ']');
    JFIELD_U32(json, &first, "runtime_layer_count", state->runtimeLayerCount);
    jo_key(json, &first, "runtime_layers");
    jo_char(json, '[');
    for (uint32_t i = 0; i < state->runtimeLayerCount; i++) {
        if (i != 0) jo_char(json, ',');
        write_room_runtime_layer(json, &state->runtimeLayers[i]);
    }
    jo_char(json, ']');
    JFIELD_U32(json, &first, "instance_count", state->instanceCount);
    jo_key(json, &first, "instances");
    write_graph_ref_array(json, state->instances, state->instanceCount);
    write_room_fixed_arrays(json, &first, state->views, state->backgrounds, state->defaultCameras);
    jo_char(json, '}');
}

static void write_room(JsonOut* json, const VssnapRoom* room) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_I32(json, &first, "current_room_index", room->currentRoomIndex);
    JFIELD_I32(json, &first, "current_room_order_position", room->currentRoomOrderPosition);
    JFIELD_U32(json, &first, "background_color", room->backgroundColor);
    JFIELD_BOOL(json, &first, "draw_background_color", room->drawBackgroundColor);
    JFIELD_BOOL(json, &first, "views_enabled", room->viewsEnabled);
    JFIELD_U32(json, &first, "next_layer_id", room->nextLayerId);
    JFIELD_U32(json, &first, "next_layer_draw_order", room->nextLayerDrawOrder);
    JFIELD_U32(json, &first, "tile_layer_count", room->tileLayerCount);
    jo_key(json, &first, "tile_layers");
    jo_char(json, '[');
    for (uint32_t i = 0; i < room->tileLayerCount; i++) {
        if (i != 0) jo_char(json, ',');
        write_room_tile_layer(json, &room->tileLayers[i]);
    }
    jo_char(json, ']');
    JFIELD_U32(json, &first, "runtime_layer_count", room->runtimeLayerCount);
    jo_key(json, &first, "runtime_layers");
    jo_char(json, '[');
    for (uint32_t i = 0; i < room->runtimeLayerCount; i++) {
        if (i != 0) jo_char(json, ',');
        write_room_runtime_layer(json, &room->runtimeLayers[i]);
    }
    jo_char(json, ']');
    write_room_fixed_arrays(json, &first, room->views, room->backgrounds, room->defaultCameras);
    jo_key(json, &first, "user_cameras");
    jo_char(json, '[');
    for (uint32_t i = 0; i < VSSNAP_ROOM_USER_CAMERA_COUNT; i++) {
        if (i != 0) jo_char(json, ',');
        write_room_camera(json, &room->userCameras[i]);
    }
    jo_char(json, ']');
    jo_key(json, &first, "surface_camera");
    write_room_camera(json, &room->surfaceCamera);
    jo_key(json, &first, "gui_camera");
    write_room_camera(json, &room->guiCamera);
    JFIELD_U32(json, &first, "saved_room_count", room->savedRoomCount);
    jo_key(json, &first, "saved_rooms");
    jo_char(json, '[');
    for (uint32_t i = 0; i < room->savedRoomCount; i++) {
        if (i != 0) jo_char(json, ',');
        write_room_saved_state(json, &room->savedRooms[i]);
    }
    jo_char(json, ']');
    jo_char(json, '}');
}

static void write_meta_value(JsonOut* json, const VssnapMeta* meta) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "schema_major", meta->schemaMajor);
    JFIELD_U32(json, &first, "schema_minor", meta->schemaMinor);
    JFIELD_U32(json, &first, "real_width", meta->realWidth);
    JFIELD_U64(json, &first, "semantic_feature_flags", meta->semanticFeatureFlags);
    JFIELD_U64(json, &first, "capture_frame", meta->captureFrame);
    jo_key(json, &first, "donor_sha256");
    jo_hex(json, meta->donorSha256, 32);
    jo_char(json, '}');
}

static void write_vspc(JsonOut* json, const VssnapVspc* vspc) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_BOOL(json, &first, "present", vspc->present);
    jo_key(json, &first, "sha256");
    jo_hex(json, vspc->sha256, 32);
    jo_char(json, '}');
}

static void write_surf(JsonOut* json, const VssnapSurf* surf) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "slot_count", surf->slotCount);
    JFIELD_I32(json, &first, "application_surface_id", surf->applicationSurfaceId);
    jo_key(json, &first, "slots");
    jo_char(json, '[');
    for (uint32_t i = 0; i < surf->slotCount; i++) {
        const VssnapSurfSlot* slot = &surf->slots[i];
        if (i != 0) jo_char(json, ',');
        bool slotFirst = true;
        jo_char(json, '{');
        JFIELD_U32(json, &slotFirst, "surface_id", slot->surfaceId);
        JFIELD_U32(json, &slotFirst, "width", slot->width);
        JFIELD_U32(json, &slotFirst, "height", slot->height);
        JFIELD_U64(json, &slotFirst, "pixel_payload_length", slot->pixelPayloadLength);
        JFIELD_BOOL(json, &slotFirst, "present", slot->present);
        JFIELD_BOOL(json, &slotFirst, "has_pixels", slot->hasPixels);
        JFIELD_U32(json, &slotFirst, "mode", slot->mode);
        if (slot->pixels != NULL && slot->pixelPayloadLength != 0) {
            Sha256 pixelHash;
            uint8_t digest[32];
            sha256_init(&pixelHash);
            sha256_update(&pixelHash, slot->pixels, (size_t)slot->pixelPayloadLength);
            sha256_final(&pixelHash, digest);
            jo_key(json, &slotFirst, "pixel_sha256");
            jo_hex(json, digest, 32);
        }
        jo_char(json, '}');
    }
    jo_char(json, ']');
    jo_char(json, '}');
}

static void write_rndr(JsonOut* json, const VssnapRndr* rndr) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "draw_color", rndr->drawColor);
    JFIELD_F32(json, &first, "draw_alpha", rndr->drawAlpha);
    JFIELD_I32(json, &first, "draw_font", rndr->drawFont);
    JFIELD_I32(json, &first, "draw_halign", rndr->drawHalign);
    JFIELD_I32(json, &first, "draw_valign", rndr->drawValign);
    JFIELD_I32(json, &first, "circle_precision", rndr->circlePrecision);
    jo_key(json, &first, "gml_matrices");
    jo_char(json, '[');
    for (uint32_t m = 0; m < VSSNAP_RNDR_MATRIX_COUNT; m++) {
        if (m != 0) jo_char(json, ',');
        write_f32_array(json, rndr->gmlMatrices[m], 16);
    }
    jo_char(json, ']');
    JFIELD_I32(json, &first, "current_shader", rndr->currentShader);
    JFIELD_BOOL(json, &first, "tex_filter", rndr->texFilter);
    JFIELD_I32(json, &first, "camera_current", rndr->cameraCurrent);
    JFIELD_F32(json, &first, "draw_depth", rndr->drawDepth);
    JFIELD_BOOL(json, &first, "legacy_texture_coordinates", rndr->legacyTextureCoordinates);
    JFIELD_BOOL(json, &first, "blend_enable", rndr->blendEnable);
    JFIELD_I32(json, &first, "blend_mode", rndr->blendMode);
    JFIELD_I32(json, &first, "blend_sfactor", rndr->blendSFactor);
    JFIELD_I32(json, &first, "blend_dfactor", rndr->blendDFactor);
    JFIELD_I32(json, &first, "blend_sfactor_alpha", rndr->blendSFactorAlpha);
    JFIELD_I32(json, &first, "blend_dfactor_alpha", rndr->blendDFactorAlpha);
    JFIELD_I32(json, &first, "blend_equation", rndr->blendEquation);
    JFIELD_BOOL(json, &first, "color_write_r", rndr->colorWriteR);
    JFIELD_BOOL(json, &first, "color_write_g", rndr->colorWriteG);
    JFIELD_BOOL(json, &first, "color_write_b", rndr->colorWriteB);
    JFIELD_BOOL(json, &first, "color_write_a", rndr->colorWriteA);
    JFIELD_BOOL(json, &first, "alpha_test_enable", rndr->alphaTestEnable);
    JFIELD_F32(json, &first, "alpha_test_ref", rndr->alphaTestRef);
    JFIELD_BOOL(json, &first, "fog_enable", rndr->fogEnable);
    JFIELD_U32(json, &first, "fog_color", rndr->fogColor);
    JFIELD_F32(json, &first, "fog_start", rndr->fogStart);
    JFIELD_F32(json, &first, "fog_end", rndr->fogEnd);
    JFIELD_BOOL(json, &first, "depth_test_enable", rndr->depthTestEnable);
    JFIELD_BOOL(json, &first, "depth_write_enable", rndr->depthWriteEnable);
    JFIELD_BOOL(json, &first, "depth_cull_enable", rndr->depthCullEnable);
    jo_char(json, '}');
}

static void write_digs(JsonOut* json, const VssnapDigs* digs) {
    // Channel names come from the canonical table in digs.c so snapdump and
    // the engine post-frame sidecar writer can never drift apart.
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "present_mask", digs->presentMask);
    jo_key(json, &first, "digests");
    jo_char(json, '{');
    bool digestFirst = true;
    for (uint32_t i = 0; i < VSSNAP_DIGS_CHANNEL_COUNT; i++) {
        jo_key(json, &digestFirst, vssnap_digs_channel_name(i));
        jo_hex(json, digs->digests[i], 32);
    }
    jo_char(json, '}');
    jo_char(json, '}');
}

static void set_json_error(char* buffer, size_t capacity, const char* format, ...) {
    if (buffer == NULL || capacity == 0) return;
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, capacity, format, args);
    va_end(args);
    buffer[capacity - 1] = '\0';
}

static void write_audi(JsonOut* json, const VssnapAudi* audi) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "voice_count", audi->voiceCount);
    JFIELD_U32(json, &first, "group_count", audi->groupCount);
    JFIELD_U64(json, &first, "loaded_audio_group_mask", audi->loadedAudioGroupMask);
    JFIELD_I32(json, &first, "next_instance_counter", audi->nextInstanceCounter);
    JFIELD_I32(json, &first, "last_music_instance", audi->lastMusicInstance);
    JFIELD_F32(json, &first, "listener_x", audi->listenerX);
    JFIELD_F32(json, &first, "listener_y", audi->listenerY);
    JFIELD_F32(json, &first, "listener_z", audi->listenerZ);
    jo_key(json, &first, "listener_gains");
    write_f32_array(json, audi->listenerGains, VSSNAP_AUDI_LISTENER_COUNT);
    JFIELD_F32(json, &first, "requested_master_gain", audi->requestedMasterGain);
    jo_key(json, &first, "voices");
    jo_char(json, '[');
    for (uint32_t i = 0; i < audi->voiceCount; i++) {
        if (i != 0) jo_char(json, ',');
        const VssnapAudiVoice* voice = &audi->voices[i];
        bool voiceFirst = true;
        jo_char(json, '{');
        JFIELD_I32(json, &voiceFirst, "instance_id", voice->instanceId);
        JFIELD_I32(json, &voiceFirst, "sound_index", voice->soundIndex);
        JFIELD_F32(json, &voiceFirst, "position_seconds", voice->positionSeconds);
        JFIELD_BOOL(json, &voiceFirst, "playing", voice->playing);
        JFIELD_BOOL(json, &voiceFirst, "looping", voice->looping);
        JFIELD_F32(json, &voiceFirst, "gain", voice->gain);
        JFIELD_F32(json, &voiceFirst, "pitch", voice->pitch);
        JFIELD_F32(json, &voiceFirst, "fade_start_gain", voice->fadeStartGain);
        JFIELD_F32(json, &voiceFirst, "fade_target_gain", voice->fadeTargetGain);
        JFIELD_F32(json, &voiceFirst, "fade_time_remaining_seconds", voice->fadeTimeRemainingSeconds);
        JFIELD_F32(json, &voiceFirst, "fade_total_time_seconds", voice->fadeTotalTimeSeconds);
        jo_char(json, '}');
    }
    jo_char(json, ']');
    jo_key(json, &first, "group_gains");
    jo_char(json, '[');
    for (uint32_t i = 0; i < audi->groupCount; i++) {
        if (i != 0) jo_char(json, ',');
        const VssnapAudiGroupGain* gain = &audi->groupGains[i];
        bool gainFirst = true;
        jo_char(json, '{');
        JFIELD_F32(json, &gainFirst, "current", gain->current);
        JFIELD_F32(json, &gainFirst, "start", gain->start);
        JFIELD_F32(json, &gainFirst, "target", gain->target);
        JFIELD_F32(json, &gainFirst, "time_remaining", gain->timeRemaining);
        JFIELD_F32(json, &gainFirst, "total_time", gain->totalTime);
        jo_char(json, '}');
    }
    jo_char(json, ']');
    jo_char(json, '}');
}

static bool write_decoded_chunk(JsonOut* json, const char fourcc[4], const uint8_t* bytes, size_t len,
                                char* decodeError, size_t decodeErrorSize) {
    decodeError[0] = '\0';
    if (memcmp(fourcc, "META", 4) == 0) {
        VssnapMeta meta;
        if (!vssnap_meta_decode_wire(bytes, len, &meta)) {
            set_json_error(decodeError, decodeErrorSize, "META wire decode failed");
            return false;
        }
        write_meta_value(json, &meta);
        return true;
    }
    if (memcmp(fourcc, "GRPH", 4) == 0) {
        VssnapGrph* grph = NULL;
        if (!vssnap_grph_decode_wire(bytes, len, &grph)) {
            set_json_error(decodeError, decodeErrorSize, "GRPH wire decode failed");
            return false;
        }
        write_grph(json, grph);
        vssnap_grph_free(grph);
        return true;
    }
    if (memcmp(fourcc, "INST", 4) == 0) {
        VssnapInst* inst = NULL;
        if (!vssnap_inst_decode_wire(bytes, len, &inst)) {
            set_json_error(decodeError, decodeErrorSize, "INST wire decode failed");
            return false;
        }
        write_inst(json, inst);
        vssnap_inst_free(inst);
        return true;
    }
    if (memcmp(fourcc, "DSCR", 4) == 0) {
        VssnapDscr* dscr = NULL;
        const char* reason = NULL;
        if (!vssnap_dscr_decode_wire_ex(bytes, len, &dscr, &reason)) {
            set_json_error(decodeError, decodeErrorSize, "DSCR wire decode failed%s%s",
                           reason != NULL ? ": " : "", reason != NULL ? reason : "");
            return false;
        }
        write_dscr(json, dscr);
        vssnap_dscr_free(dscr);
        return true;
    }
    if (memcmp(fourcc, "FILE", 4) == 0) {
        VssnapFile* file = NULL;
        if (!vssnap_file_decode_wire(bytes, len, &file)) {
            set_json_error(decodeError, decodeErrorSize, "FILE wire decode failed");
            return false;
        }
        write_file_chunk(json, file);
        vssnap_file_free(file);
        return true;
    }
    if (memcmp(fourcc, "TIME", 4) == 0) {
        VssnapTime* timeValue = NULL;
        if (!vssnap_time_decode_wire(bytes, len, &timeValue)) {
            set_json_error(decodeError, decodeErrorSize, "TIME wire decode failed");
            return false;
        }
        write_time(json, timeValue);
        vssnap_time_free(timeValue);
        return true;
    }
    if (memcmp(fourcc, "INPT", 4) == 0) {
        VssnapInpt* input = NULL;
        if (!vssnap_inpt_decode_wire(bytes, len, &input)) {
            set_json_error(decodeError, decodeErrorSize, "INPT wire decode failed");
            return false;
        }
        write_inpt(json, input);
        vssnap_inpt_free(input);
        return true;
    }
    if (memcmp(fourcc, "ROOM", 4) == 0) {
        VssnapRoom* room = NULL;
        if (!vssnap_room_decode_wire(bytes, len, &room)) {
            set_json_error(decodeError, decodeErrorSize, "ROOM wire decode failed");
            return false;
        }
        write_room(json, room);
        vssnap_room_free(room);
        return true;
    }
    if (memcmp(fourcc, "VSPC", 4) == 0) {
        VssnapVspc* vspc = NULL;
        if (!vssnap_vspc_decode_wire(bytes, len, &vspc)) {
            set_json_error(decodeError, decodeErrorSize, "VSPC wire decode failed");
            return false;
        }
        write_vspc(json, vspc);
        vssnap_vspc_free(vspc);
        return true;
    }
    if (memcmp(fourcc, "SURF", 4) == 0) {
        VssnapSurf* surf = NULL;
        const char* reason = NULL;
        if (!vssnap_surf_decode_wire_ex(bytes, len, &surf, &reason)) {
            set_json_error(decodeError, decodeErrorSize, "SURF wire decode failed%s%s",
                           reason != NULL ? ": " : "", reason != NULL ? reason : "");
            return false;
        }
        write_surf(json, surf);
        vssnap_surf_free(surf);
        return true;
    }
    if (memcmp(fourcc, "AUDI", 4) == 0) {
        VssnapAudi* audi = NULL;
        const char* reason = NULL;
        if (!vssnap_audi_decode_wire_ex(bytes, len, &audi, &reason)) {
            set_json_error(decodeError, decodeErrorSize, "AUDI wire decode failed%s%s",
                           reason != NULL ? ": " : "", reason != NULL ? reason : "");
            return false;
        }
        write_audi(json, audi);
        vssnap_audi_free(audi);
        return true;
    }
    if (memcmp(fourcc, "RNDR", 4) == 0) {
        VssnapRndr* rndr = NULL;
        const char* reason = NULL;
        if (!vssnap_rndr_decode_wire_ex(bytes, len, &rndr, &reason)) {
            set_json_error(decodeError, decodeErrorSize, "RNDR wire decode failed%s%s",
                           reason != NULL ? ": " : "", reason != NULL ? reason : "");
            return false;
        }
        write_rndr(json, rndr);
        vssnap_rndr_free(rndr);
        return true;
    }
    if (memcmp(fourcc, "DIGS", 4) == 0) {
        VssnapDigs* digs = NULL;
        if (!vssnap_digs_decode_wire(bytes, len, &digs)) {
            set_json_error(decodeError, decodeErrorSize, "DIGS wire decode failed");
            return false;
        }
        write_digs(json, digs);
        vssnap_digs_free(digs);
        return true;
    }
    set_json_error(decodeError, decodeErrorSize, "no layer-1 decoder for chunk %.4s", fourcc);
    return false;
}

/* Decode-only preflight. The streaming renderer cannot retract an already
 * emitted status prefix, so malformed payloads are proven before the value
 * emitter runs. Valid decode then re-decodes once for rendering; this is
 * diagnostic tooling, not a hot path. */
static bool probe_decoded_chunk(const char fourcc[4], const uint8_t* bytes, size_t len,
                                char* decodeError, size_t decodeErrorSize) {
    decodeError[0] = '\0';
    if (memcmp(fourcc, "META", 4) == 0) {
        VssnapMeta meta;
        if (!vssnap_meta_decode_wire(bytes, len, &meta)) {
            set_json_error(decodeError, decodeErrorSize, "META wire decode failed");
            return false;
        }
        return true;
    }

#define VSSNAP_JSON_PROBE_ALLOC(fourccText, objectType, decodeFn, freeFn) \
    if (memcmp(fourcc, fourccText, 4) == 0) { \
        objectType* object = NULL; \
        if (!decodeFn(bytes, len, &object)) { \
            set_json_error(decodeError, decodeErrorSize, fourccText " wire decode failed"); \
            return false; \
        } \
        freeFn(object); \
        return true; \
    }

    VSSNAP_JSON_PROBE_ALLOC("GRPH", VssnapGrph, vssnap_grph_decode_wire, vssnap_grph_free)
    VSSNAP_JSON_PROBE_ALLOC("INST", VssnapInst, vssnap_inst_decode_wire, vssnap_inst_free)
    VSSNAP_JSON_PROBE_ALLOC("DSCR", VssnapDscr, vssnap_dscr_decode_wire, vssnap_dscr_free)
    VSSNAP_JSON_PROBE_ALLOC("FILE", VssnapFile, vssnap_file_decode_wire, vssnap_file_free)
    VSSNAP_JSON_PROBE_ALLOC("TIME", VssnapTime, vssnap_time_decode_wire, vssnap_time_free)
    VSSNAP_JSON_PROBE_ALLOC("INPT", VssnapInpt, vssnap_inpt_decode_wire, vssnap_inpt_free)
    VSSNAP_JSON_PROBE_ALLOC("ROOM", VssnapRoom, vssnap_room_decode_wire, vssnap_room_free)
    VSSNAP_JSON_PROBE_ALLOC("VSPC", VssnapVspc, vssnap_vspc_decode_wire, vssnap_vspc_free)
    VSSNAP_JSON_PROBE_ALLOC("SURF", VssnapSurf, vssnap_surf_decode_wire, vssnap_surf_free)
    VSSNAP_JSON_PROBE_ALLOC("AUDI", VssnapAudi, vssnap_audi_decode_wire, vssnap_audi_free)
    VSSNAP_JSON_PROBE_ALLOC("RNDR", VssnapRndr, vssnap_rndr_decode_wire, vssnap_rndr_free)
    VSSNAP_JSON_PROBE_ALLOC("DIGS", VssnapDigs, vssnap_digs_decode_wire, vssnap_digs_free)

#undef VSSNAP_JSON_PROBE_ALLOC

    set_json_error(decodeError, decodeErrorSize, "no layer-1 decoder for chunk %.4s", fourcc);
    return false;
}

bool vssnap_json_dump_container(const char* path, const char* chunkFilter,
                                FILE* out, char* errorBuffer, size_t errorBufferSize) {
    if (errorBuffer != NULL && errorBufferSize != 0) errorBuffer[0] = '\0';
    if (path == NULL || out == NULL) {
        set_json_error(errorBuffer, errorBufferSize, "snapdump path/output argument is null");
        return false;
    }
    if (chunkFilter != NULL) {
        bool shape = strlen(chunkFilter) == 4;
        for (size_t i = 0; shape && i < 4; i++) {
            unsigned char c = (unsigned char)chunkFilter[i];
            if (c < 0x20 || c > 0x7e) shape = false;
        }
        if (!shape || !vssnap_fourcc_is_registered(chunkFilter)) {
            set_json_error(errorBuffer, errorBufferSize, "--chunk must be a registered four-character chunk fourcc");
            return false;
        }
    }

    VssnapReader* reader = vssnap_reader_open(path);
    if (reader == NULL) {
        set_json_error(errorBuffer, errorBufferSize, "%s", vssnap_last_diagnostic());
        return false;
    }

    JsonOut json = {out, false};
    bool first = true;
    jo_raw(&json, "{\"format\":\"vssnap1-snapdump\"");
    first = false;
    JFIELD_U32(&json, &first, "format_version", 1);
    JFIELD_BOOL(&json, &first, "authoritative", false);

    const VssnapMeta* meta = vssnap_reader_meta(reader);
    jo_key(&json, &first, "meta");
    {
        bool metaFirst = true;
        jo_char(&json, '{');
        JFIELD_U32(&json, &metaFirst, "schema_major", meta->schemaMajor);
        JFIELD_U32(&json, &metaFirst, "schema_minor", meta->schemaMinor);
        JFIELD_U32(&json, &metaFirst, "real_width", meta->realWidth);
        JFIELD_U64(&json, &metaFirst, "semantic_feature_flags", meta->semanticFeatureFlags);
        JFIELD_U64(&json, &metaFirst, "capture_frame", meta->captureFrame);
        jo_key(&json, &metaFirst, "donor_sha256");
        jo_hex(&json, meta->donorSha256, 32);
        JFIELD_STR(&json, &metaFirst, "engine_commit", meta->engineCommit);
        JFIELD_STR(&json, &metaFirst, "wad_version", meta->wadVersion);
        JFIELD_STR(&json, &metaFirst, "capture_lane", meta->captureLane);
        JFIELD_STR(&json, &metaFirst, "meta_visibility", meta->metaVisibility);
        JFIELD_STR(&json, &metaFirst, "artifact_provenance", meta->artifactProvenance);
        jo_char(&json, '}');
    }

    jo_key(&json, &first, "chunks");
    jo_char(&json, '[');
    bool emittedChunk = false;
    uint32_t count = vssnap_reader_chunk_count(reader);
    for (uint32_t i = 0; i < count; i++) {
        VssnapChunkInfo info;
        if (!vssnap_reader_chunk_info_at(reader, i, &info)) continue;
        if (chunkFilter != NULL && memcmp(info.fourcc, chunkFilter, 4) != 0) continue;
        if (emittedChunk) jo_char(&json, ',');
        emittedChunk = true;

        char fourccText[5] = {0};
        memcpy(fourccText, info.fourcc, 4);
        bool chunkFirst = true;
        jo_char(&json, '{');
        JFIELD_STR(&json, &chunkFirst, "fourcc", fourccText);
        JFIELD_U32(&json, &chunkFirst, "schema_version", info.schemaVersion);
        JFIELD_U32(&json, &chunkFirst, "flags", info.flags);
        JFIELD_U64(&json, &chunkFirst, "uncompressed_size", info.uncompressedSize);
        JFIELD_U64(&json, &chunkFirst, "compressed_size", info.compressedSize);
        jo_key(&json, &chunkFirst, "sha256");
        jo_hex(&json, info.sha256, 32);
        JFIELD_U64(&json, &chunkFirst, "offset", info.offset);
        jo_key(&json, &chunkFirst, "decode");
        jo_char(&json, '{');

        uint8_t* payload = NULL;
        size_t payloadLen = 0;
        VssnapError payloadError = vssnap_reader_chunk(reader, info.fourcc, &payload, &payloadLen, NULL);
        bool decodeFirst = true;
        if (payloadError != VSSNAP_OK) {
            JFIELD_STR(&json, &decodeFirst, "status", "error");
            JFIELD_STR(&json, &decodeFirst, "error", vssnap_last_diagnostic());
        } else {
            char decodeError[256];
            if (!probe_decoded_chunk(info.fourcc, payload, payloadLen,
                                     decodeError, sizeof(decodeError))) {
                JFIELD_STR(&json, &decodeFirst, "status", "error");
                JFIELD_STR(&json, &decodeFirst, "error", decodeError);
            } else {
                jo_raw(&json, "\"status\":\"ok\",\"value\":");
                bool ok = write_decoded_chunk(&json, info.fourcc, payload, payloadLen,
                                              decodeError, sizeof(decodeError));
                if (!ok) json.writeError = true;
            }
        }
        jo_char(&json, '}');
        jo_char(&json, '}');
        free(payload);
    }
    jo_char(&json, ']');
    jo_char(&json, '}');
    jo_char(&json, '\n');

    vssnap_reader_close(reader);
    if (json.writeError || ferror(out) || fflush(out) != 0) {
        set_json_error(errorBuffer, errorBufferSize, "could not write snapdump JSON output");
        return false;
    }
    return true;
}
