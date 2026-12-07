/* Included once by vssnap_json.c; not a standalone translation unit. */

static void write_dscr_rvalue_slots(JsonOut* json, const VssnapDscrRValuePoolSlot* slots, uint32_t count) {
    jo_char(json, '[');
    for (uint32_t i = 0; i < count; i++) {
        if (i != 0) jo_char(json, ',');
        bool first = true;
        jo_char(json, '{');
        JFIELD_BOOL(json, &first, "freed", slots[i].freed);
        JFIELD_U32(json, &first, "item_count", slots[i].itemCount);
        jo_key(json, &first, "items");
        write_rvalue_array(json, slots[i].items, slots[i].itemCount);
        jo_char(json, '}');
    }
    jo_char(json, ']');
}

static void write_dscr(JsonOut* json, const VssnapDscr* dscr) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "ds_list_count", dscr->dsListCount);
    JFIELD_U32(json, &first, "ds_queue_count", dscr->dsQueueCount);
    JFIELD_U32(json, &first, "ds_stack_count", dscr->dsStackCount);
    JFIELD_U32(json, &first, "ds_priority_count", dscr->dsPriorityCount);
    JFIELD_U32(json, &first, "ds_grid_count", dscr->dsGridCount);
    JFIELD_U32(json, &first, "ds_map_count", dscr->dsMapCount);
    JFIELD_U32(json, &first, "buffer_count", dscr->bufferCount);
    JFIELD_U32(json, &first, "mp_grid_count", dscr->mpGridCount);

    jo_key(json, &first, "ds_lists");
    write_dscr_rvalue_slots(json, dscr->dsLists, dscr->dsListCount);
    jo_key(json, &first, "ds_queues");
    write_dscr_rvalue_slots(json, dscr->dsQueues, dscr->dsQueueCount);
    jo_key(json, &first, "ds_stacks");
    write_dscr_rvalue_slots(json, dscr->dsStacks, dscr->dsStackCount);

    jo_key(json, &first, "ds_priorities");
    jo_char(json, '[');
    for (uint32_t i = 0; i < dscr->dsPriorityCount; i++) {
        if (i != 0) jo_char(json, ',');
        const VssnapDscrDsPrioritySlot* slot = &dscr->dsPriorities[i];
        bool slotFirst = true;
        jo_char(json, '{');
        JFIELD_BOOL(json, &slotFirst, "freed", slot->freed);
        JFIELD_U32(json, &slotFirst, "item_count", slot->itemCount);
        jo_key(json, &slotFirst, "items");
        jo_char(json, '[');
        for (uint32_t k = 0; k < slot->itemCount; k++) {
            if (k != 0) jo_char(json, ',');
            bool itemFirst = true;
            jo_char(json, '{');
            JFIELD_F64(json, &itemFirst, "depth", slot->items[k].depth);
            jo_key(json, &itemFirst, "item");
            write_rvalue(json, &slot->items[k].item);
            jo_char(json, '}');
        }
        jo_char(json, ']');
        jo_char(json, '}');
    }
    jo_char(json, ']');

    jo_key(json, &first, "ds_grids");
    jo_char(json, '[');
    for (uint32_t i = 0; i < dscr->dsGridCount; i++) {
        if (i != 0) jo_char(json, ',');
        const VssnapDscrDsGridSlot* slot = &dscr->dsGrids[i];
        bool slotFirst = true;
        jo_char(json, '{');
        JFIELD_BOOL(json, &slotFirst, "freed", slot->freed);
        JFIELD_I32(json, &slotFirst, "width", slot->width);
        JFIELD_I32(json, &slotFirst, "height", slot->height);
        JFIELD_U64(json, &slotFirst, "cell_count", slot->cellCount);
        jo_key(json, &slotFirst, "cells");
        write_rvalue_array(json, slot->cells, slot->cellCount);
        jo_char(json, '}');
    }
    jo_char(json, ']');

    jo_key(json, &first, "ds_maps");
    jo_char(json, '[');
    for (uint32_t i = 0; i < dscr->dsMapCount; i++) {
        if (i != 0) jo_char(json, ',');
        const VssnapDscrDsMapSlot* slot = &dscr->dsMaps[i];
        bool slotFirst = true;
        jo_char(json, '{');
        JFIELD_U32(json, &slotFirst, "entry_count", slot->entryCount);
        jo_key(json, &slotFirst, "entries");
        jo_char(json, '[');
        for (uint32_t k = 0; k < slot->entryCount; k++) {
            if (k != 0) jo_char(json, ',');
            bool entryFirst = true;
            jo_char(json, '{');
            JFIELD_U32(json, &entryFirst, "key_length", slot->entries[k].keyLength);
            JFIELD_STR(json, &entryFirst, "key", slot->entries[k].key);
            jo_key(json, &entryFirst, "value");
            write_rvalue(json, &slot->entries[k].value);
            jo_char(json, '}');
        }
        jo_char(json, ']');
        jo_char(json, '}');
    }
    jo_char(json, ']');

    jo_key(json, &first, "buffers");
    jo_char(json, '[');
    for (uint32_t i = 0; i < dscr->bufferCount; i++) {
        if (i != 0) jo_char(json, ',');
        const VssnapDscrBufferSlot* slot = &dscr->buffers[i];
        bool slotFirst = true;
        jo_char(json, '{');
        JFIELD_BOOL(json, &slotFirst, "is_valid", slot->isValid);
        JFIELD_I32(json, &slotFirst, "size", slot->size);
        JFIELD_I32(json, &slotFirst, "position", slot->position);
        JFIELD_I32(json, &slotFirst, "used_size", slot->usedSize);
        JFIELD_I32(json, &slotFirst, "alignment", slot->alignment);
        JFIELD_I32(json, &slotFirst, "type", slot->type);
        JFIELD_U64(json, &slotFirst, "byte_length", slot->byteLength);
        jo_key(json, &slotFirst, "bytes_hex");
        jo_hex(json, slot->bytes, slot->byteLength);
        jo_char(json, '}');
    }
    jo_char(json, ']');

    jo_key(json, &first, "mp_grids");
    jo_char(json, '[');
    for (uint32_t i = 0; i < dscr->mpGridCount; i++) {
        if (i != 0) jo_char(json, ',');
        const VssnapDscrMpGridSlot* slot = &dscr->mpGrids[i];
        bool slotFirst = true;
        jo_char(json, '{');
        JFIELD_BOOL(json, &slotFirst, "in_use", slot->inUse);
        JFIELD_F64(json, &slotFirst, "left", slot->left);
        JFIELD_F64(json, &slotFirst, "top", slot->top);
        JFIELD_I32(json, &slotFirst, "hcells", slot->hcells);
        JFIELD_I32(json, &slotFirst, "vcells", slot->vcells);
        JFIELD_F64(json, &slotFirst, "cell_width", slot->cellWidth);
        JFIELD_F64(json, &slotFirst, "cell_height", slot->cellHeight);
        JFIELD_U64(json, &slotFirst, "cell_count", slot->cellCount);
        jo_key(json, &slotFirst, "cells");
        write_u8_array(json, slot->cells, slot->cellCount);
        jo_char(json, '}');
    }
    jo_char(json, ']');
    jo_char(json, '}');
}

static void write_file_ini(JsonOut* json, const VssnapFileIni* ini) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_U32(json, &first, "section_count", ini->sectionCount);
    jo_key(json, &first, "sections");
    jo_char(json, '[');
    for (uint32_t i = 0; i < ini->sectionCount; i++) {
        if (i != 0) jo_char(json, ',');
        const VssnapFileIniSection* section = &ini->sections[i];
        bool sectionFirst = true;
        jo_char(json, '{');
        JFIELD_U32(json, &sectionFirst, "name_length", section->nameLength);
        JFIELD_STR(json, &sectionFirst, "name", section->name);
        JFIELD_U32(json, &sectionFirst, "key_count", section->keyCount);
        jo_key(json, &sectionFirst, "keys");
        jo_char(json, '[');
        for (uint32_t k = 0; k < section->keyCount; k++) {
            if (k != 0) jo_char(json, ',');
            bool keyFirst = true;
            jo_char(json, '{');
            JFIELD_U32(json, &keyFirst, "key_length", section->keys[k].keyLength);
            JFIELD_STR(json, &keyFirst, "key", section->keys[k].key);
            JFIELD_U32(json, &keyFirst, "value_length", section->keys[k].valueLength);
            JFIELD_STR(json, &keyFirst, "value", section->keys[k].value);
            jo_char(json, '}');
        }
        jo_char(json, ']');
        jo_char(json, '}');
    }
    jo_char(json, ']');
    jo_char(json, '}');
}

static void write_file_ini_state(JsonOut* json, const VssnapFileIniState* state) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_BOOL(json, &first, "present", state->present);
    JFIELD_BOOL(json, &first, "dirty", state->dirty);
    JFIELD_BOOL(json, &first, "path_present", state->pathPresent);
    JFIELD_U32(json, &first, "path_length", state->pathLength);
    if (state->pathPresent) JFIELD_STR(json, &first, "path", state->path);
    jo_key(json, &first, "ini");
    write_file_ini(json, &state->ini);
    jo_char(json, '}');
}

static void write_file_chunk(JsonOut* json, const VssnapFile* file) {
    bool first = true;
    jo_char(json, '{');
    jo_key(json, &first, "current");
    write_file_ini_state(json, &file->current);
    jo_key(json, &first, "cached");
    write_file_ini_state(json, &file->cached);
    jo_char(json, '}');
}

static void write_time(JsonOut* json, const VssnapTime* timeValue) {
    bool first = true;
    jo_char(json, '{');
    JFIELD_F64(json, &first, "delta_time", timeValue->deltaTime);
    JFIELD_F64(json, &first, "os_time_ms", timeValue->osTimeMs);
    JFIELD_U64(json, &first, "session_time_nanos", timeValue->sessionTimeNanos);
    jo_key(json, &first, "random_state");
    write_u32_array(json, timeValue->randomState, VSSNAP_TIME_RANDOM_STATE_COUNT);
    JFIELD_U32(json, &first, "random_index", timeValue->randomIndex);
    JFIELD_U32(json, &first, "initial_random_seed", timeValue->initialRandomSeed);
    JFIELD_BOOL(json, &first, "randomize_entropy_enabled", timeValue->randomizeEntropyEnabled);
    JFIELD_F64(json, &first, "game_speed_override", timeValue->gameSpeedOverride);
    JFIELD_F64(json, &first, "fps", timeValue->fps);
    JFIELD_F64(json, &first, "fps_real", timeValue->fpsReal);
    jo_char(json, '}');
}

static void write_inpt(JsonOut* json, const VssnapInpt* input) {
    bool first = true;
    jo_char(json, '{');
    jo_key(json, &first, "keyboard");
    {
        bool kb = true;
        jo_char(json, '{');
        jo_key(json, &kb, "key_down");
        write_u8_array(json, input->keyboard.keyDown, VSSNAP_INPT_KEY_COUNT);
        jo_key(json, &kb, "key_pressed");
        write_u8_array(json, input->keyboard.keyPressed, VSSNAP_INPT_KEY_COUNT);
        jo_key(json, &kb, "key_released");
        write_u8_array(json, input->keyboard.keyReleased, VSSNAP_INPT_KEY_COUNT);
        jo_key(json, &kb, "key_map");
        write_i32_array(json, input->keyboard.keyMap, VSSNAP_INPT_KEY_COUNT);
        JFIELD_I32(json, &kb, "last_key", input->keyboard.lastKey);
        JFIELD_I32(json, &kb, "last_non_save_state_key", input->keyboard.lastNonSaveStateKey);
        jo_key(json, &kb, "last_char");
        write_u8_array(json, input->keyboard.lastChar, 2);
        JFIELD_U32(json, &kb, "string_length", input->keyboard.stringLength);
        JFIELD_STR(json, &kb, "string", input->keyboard.string);
        jo_char(json, '}');
    }

    jo_key(json, &first, "mouse");
    {
        bool mouse = true;
        jo_char(json, '{');
        JFIELD_F64(json, &mouse, "screen_x", input->mouse.screenX);
        JFIELD_F64(json, &mouse, "screen_y", input->mouse.screenY);
        JFIELD_F64(json, &mouse, "normalized_x", input->mouse.normalizedX);
        JFIELD_F64(json, &mouse, "normalized_y", input->mouse.normalizedY);
        JFIELD_F64(json, &mouse, "room_x", input->mouse.roomX);
        JFIELD_F64(json, &mouse, "room_y", input->mouse.roomY);
        jo_key(json, &mouse, "button_down");
        write_u8_array(json, input->mouse.buttonDown, VSSNAP_INPT_MOUSE_BUTTON_COUNT);
        jo_key(json, &mouse, "button_pressed");
        write_u8_array(json, input->mouse.buttonPressed, VSSNAP_INPT_MOUSE_BUTTON_COUNT);
        jo_key(json, &mouse, "button_released");
        write_u8_array(json, input->mouse.buttonReleased, VSSNAP_INPT_MOUSE_BUTTON_COUNT);
        JFIELD_BOOL(json, &mouse, "wheel_up", input->mouse.wheelUp);
        JFIELD_BOOL(json, &mouse, "wheel_down", input->mouse.wheelDown);
        JFIELD_I32(json, &mouse, "current_button", input->mouse.currentButton);
        JFIELD_I32(json, &mouse, "last_button", input->mouse.lastButton);
        jo_char(json, '}');
    }

    JFIELD_I32(json, &first, "connected_count", input->connectedCount);
    jo_key(json, &first, "gamepads");
    jo_char(json, '[');
    for (uint32_t i = 0; i < VSSNAP_INPT_GAMEPAD_COUNT; i++) {
        if (i != 0) jo_char(json, ',');
        const VssnapInptGamepad* pad = &input->gamepads[i];
        bool gp = true;
        jo_char(json, '{');
        JFIELD_BOOL(json, &gp, "connected_prev", pad->connectedPrev);
        JFIELD_BOOL(json, &gp, "connected", pad->connected);
        JFIELD_I32(json, &gp, "jid", pad->jid);
        JFIELD_U32(json, &gp, "description_length", pad->descriptionLength);
        JFIELD_STR(json, &gp, "description", pad->description);
        JFIELD_U32(json, &gp, "guid_length", pad->guidLength);
        JFIELD_STR(json, &gp, "guid", pad->guid);
        jo_key(json, &gp, "button_down_prev");
        write_u8_array(json, pad->buttonDownPrev, VSSNAP_INPT_GAMEPAD_BUTTON_COUNT);
        jo_key(json, &gp, "button_down");
        write_u8_array(json, pad->buttonDown, VSSNAP_INPT_GAMEPAD_BUTTON_COUNT);
        jo_key(json, &gp, "button_pressed");
        write_u8_array(json, pad->buttonPressed, VSSNAP_INPT_GAMEPAD_BUTTON_COUNT);
        jo_key(json, &gp, "button_released");
        write_u8_array(json, pad->buttonReleased, VSSNAP_INPT_GAMEPAD_BUTTON_COUNT);
        jo_key(json, &gp, "button_value");
        write_f32_array(json, pad->buttonValue, VSSNAP_INPT_GAMEPAD_BUTTON_COUNT);
        jo_key(json, &gp, "axis_value");
        write_f32_array(json, pad->axisValue, VSSNAP_INPT_GAMEPAD_AXIS_COUNT);
        JFIELD_F32(json, &gp, "deadzone", pad->deadzone);
        JFIELD_F32(json, &gp, "trigger_threshold", pad->triggerThreshold);
        jo_char(json, '}');
    }
    jo_char(json, ']');
    jo_char(json, '}');
}
