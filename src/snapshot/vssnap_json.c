#include "snapshot/vssnap_json.h"

#include "snapshot/sha256.h"
#include "snapshot/vssnap.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  FILE *out;
  bool writeError;
} JsonOut;

static void jo_raw(JsonOut *json, const char *text) {
  if (!json->writeError && fputs(text, json->out) < 0)
    json->writeError = true;
}

static void jo_char(JsonOut *json, char c) {
  if (!json->writeError && fputc((unsigned char)c, json->out) == EOF)
    json->writeError = true;
}

static void jo_string_len(JsonOut *json, const void *bytesPtr, size_t len) {
  static const char hex[] = "0123456789abcdef";
  const uint8_t *bytes = (const uint8_t *)bytesPtr;
  jo_char(json, '"');
  for (size_t i = 0; i < len; i++) {
    uint8_t c = bytes[i];
    switch (c) {
    case '"':
      jo_raw(json, "\\\"");
      break;
    case '\\':
      jo_raw(json, "\\\\");
      break;
    case '\b':
      jo_raw(json, "\\b");
      break;
    case '\f':
      jo_raw(json, "\\f");
      break;
    case '\n':
      jo_raw(json, "\\n");
      break;
    case '\r':
      jo_raw(json, "\\r");
      break;
    case '\t':
      jo_raw(json, "\\t");
      break;
    default:
      if (c < 0x20) {
        char escape[7] = {'\\',         'u', '0', '0', hex[(c >> 4) & 0xf],
                          hex[c & 0xf], '\0'};
        jo_raw(json, escape);
      } else {
        jo_char(json, (char)c);
      }
      break;
    }
  }
  jo_char(json, '"');
}

static void jo_string(JsonOut *json, const char *text) {
  jo_string_len(json, text != NULL ? text : "",
                text != NULL ? strlen(text) : 0);
}

static void jo_key(JsonOut *json, bool *first, const char *key) {
  if (!*first)
    jo_char(json, ',');
  jo_string(json, key);
  jo_char(json, ':');
  *first = false;
}

static void jo_bool(JsonOut *json, bool value) {
  jo_raw(json, value ? "true" : "false");
}

static void jo_i64(JsonOut *json, int64_t value) {
  char buffer[64];
  snprintf(buffer, sizeof(buffer), "%" PRId64, value);
  jo_raw(json, buffer);
}

static void jo_u64(JsonOut *json, uint64_t value) {
  char buffer[64];
  snprintf(buffer, sizeof(buffer), "%" PRIu64, value);
  jo_raw(json, buffer);
}

static void jo_double(JsonOut *json, double value) {
  char buffer[64];
  snprintf(buffer, sizeof(buffer), "%.17g", value);
  jo_raw(json, buffer);
}

static void jo_float(JsonOut *json, float value) {
  char buffer[64];
  snprintf(buffer, sizeof(buffer), "%.9g", (double)value);
  jo_raw(json, buffer);
}

static void jo_hex(JsonOut *json, const uint8_t *bytes, size_t len) {
  static const char hex[] = "0123456789abcdef";
  jo_char(json, '"');
  for (size_t i = 0; i < len; i++) {
    jo_char(json, hex[(bytes[i] >> 4) & 0xf]);
    jo_char(json, hex[bytes[i] & 0xf]);
  }
  jo_char(json, '"');
}

#define JFIELD_BOOL(j, first, name, value)                                     \
  do {                                                                         \
    jo_key((j), (first), (name));                                              \
    jo_bool((j), (bool)((value) != 0));                                        \
  } while (0)
#define JFIELD_I32(j, first, name, value)                                      \
  do {                                                                         \
    jo_key((j), (first), (name));                                              \
    jo_i64((j), (int64_t)(value));                                             \
  } while (0)
#define JFIELD_U32(j, first, name, value)                                      \
  do {                                                                         \
    jo_key((j), (first), (name));                                              \
    jo_u64((j), (uint64_t)(uint32_t)(value));                                  \
  } while (0)
#define JFIELD_U64(j, first, name, value)                                      \
  do {                                                                         \
    jo_key((j), (first), (name));                                              \
    jo_u64((j), (uint64_t)(value));                                            \
  } while (0)
#define JFIELD_F32(j, first, name, value)                                      \
  do {                                                                         \
    jo_key((j), (first), (name));                                              \
    jo_float((j), (value));                                                    \
  } while (0)
#define JFIELD_F64(j, first, name, value)                                      \
  do {                                                                         \
    jo_key((j), (first), (name));                                              \
    jo_double((j), (value));                                                   \
  } while (0)
#define JFIELD_STR(j, first, name, value)                                      \
  do {                                                                         \
    jo_key((j), (first), (name));                                              \
    jo_string((j), (value));                                                   \
  } while (0)

static void write_graph_ref(JsonOut *json, VssnapGraphRef ref) {
  bool first = true;
  jo_char(json, '{');
  JFIELD_U32(json, &first, "kind", ref.kind);
  JFIELD_U32(json, &first, "id", ref.id);
  jo_char(json, '}');
}

static void write_u8_array(JsonOut *json, const uint8_t *values, size_t count) {
  jo_char(json, '[');
  for (size_t i = 0; i < count; i++) {
    if (i != 0)
      jo_char(json, ',');
    jo_u64(json, values[i]);
  }
  jo_char(json, ']');
}

static void write_i32_array(JsonOut *json, const int32_t *values,
                            size_t count) {
  jo_char(json, '[');
  for (size_t i = 0; i < count; i++) {
    if (i != 0)
      jo_char(json, ',');
    jo_i64(json, values[i]);
  }
  jo_char(json, ']');
}

static void write_u32_array(JsonOut *json, const uint32_t *values,
                            size_t count) {
  jo_char(json, '[');
  for (size_t i = 0; i < count; i++) {
    if (i != 0)
      jo_char(json, ',');
    jo_u64(json, values[i]);
  }
  jo_char(json, ']');
}

static void write_f32_array(JsonOut *json, const float *values, size_t count) {
  jo_char(json, '[');
  for (size_t i = 0; i < count; i++) {
    if (i != 0)
      jo_char(json, ',');
    jo_float(json, values[i]);
  }
  jo_char(json, ']');
}

static void write_rvalue(JsonOut *json, const VssnapWireRValue *value) {
  bool first = true;
  jo_char(json, '{');
  JFIELD_U32(json, &first, "type", value->type);
  JFIELD_BOOL(json, &first, "owns_reference", value->ownsReference);
  JFIELD_U32(json, &first, "gml_stack_type", value->gmlStackType);
  JFIELD_U32(json, &first, "asset_ref_type", value->assetRefType);
  switch (value->type) {
  case VSSNAP_WIRE_RVALUE_STRING:
    JFIELD_U32(json, &first, "string_storage", value->stringStorage);
    JFIELD_U32(json, &first, "string_index", value->stringIndex);
    break;
  case VSSNAP_WIRE_RVALUE_INT32:
  case VSSNAP_WIRE_RVALUE_ASSETREF:
    JFIELD_I32(json, &first, "int32", value->int32);
    break;
  case VSSNAP_WIRE_RVALUE_INT64:
    JFIELD_U64(json, &first, "int64_bits", (uint64_t)value->int64);
    jo_key(json, &first, "int64");
    jo_i64(json, value->int64);
    break;
  case VSSNAP_WIRE_RVALUE_BOOL:
    JFIELD_BOOL(json, &first, "bool", value->int32 != 0);
    break;
  case VSSNAP_WIRE_RVALUE_REAL:
    JFIELD_F64(json, &first, "real", value->real);
    break;
  case VSSNAP_WIRE_RVALUE_ARRAY:
  case VSSNAP_WIRE_RVALUE_METHOD:
  case VSSNAP_WIRE_RVALUE_STRUCT:
    jo_key(json, &first, "object_ref");
    write_graph_ref(json, value->objectRef);
    break;
  default:
    break;
  }
  jo_char(json, '}');
}

static void write_rvalue_array(JsonOut *json, const VssnapWireRValue *values,
                               size_t count) {
  jo_char(json, '[');
  for (size_t i = 0; i < count; i++) {
    if (i != 0)
      jo_char(json, ',');
    write_rvalue(json, &values[i]);
  }
  jo_char(json, ']');
}

static void write_self_var(JsonOut *json, const VssnapWireSelfVar *selfVar) {
  bool first = true;
  jo_char(json, '{');
  JFIELD_I32(json, &first, "key", selfVar->key);
  jo_key(json, &first, "value");
  write_rvalue(json, &selfVar->value);
  jo_char(json, '}');
}

static void write_wire_instance(JsonOut *json, const VssnapWireInstance *inst) {
  bool first = true;
  jo_char(json, '{');
  JFIELD_U32(json, &first, "instance_id", inst->instanceId);
  JFIELD_I32(json, &first, "object_index", inst->objectIndex);
  JFIELD_I32(json, &first, "room_index", inst->roomIndex);
  JFIELD_BOOL(json, &first, "pinned", inst->pinned);
  JFIELD_I32(json, &first, "constructor_code_index",
             inst->constructorCodeIndex);
  jo_key(json, &first, "static_parent");
  write_graph_ref(json, inst->staticParent);
  JFIELD_F32(json, &first, "x", inst->x);
  JFIELD_F32(json, &first, "y", inst->y);
  JFIELD_F32(json, &first, "xprevious", inst->xprevious);
  JFIELD_F32(json, &first, "yprevious", inst->yprevious);
  JFIELD_F32(json, &first, "xstart", inst->xstart);
  JFIELD_F32(json, &first, "ystart", inst->ystart);
  JFIELD_BOOL(json, &first, "persistent", inst->persistent);
  JFIELD_BOOL(json, &first, "solid", inst->solid);
  JFIELD_BOOL(json, &first, "active", inst->active);
  JFIELD_BOOL(json, &first, "destroyed", inst->destroyed);
  JFIELD_BOOL(json, &first, "visible", inst->visible);
  JFIELD_BOOL(json, &first, "create_event_fired", inst->createEventFired);
  JFIELD_BOOL(json, &first, "outside_room", inst->outsideRoom);
  JFIELD_BOOL(json, &first, "mouse_over", inst->mouseOver);
  JFIELD_U32(json, &first, "active_alarm_mask", inst->activeAlarmMask);
  JFIELD_BOOL(json, &first, "cleanup_event_fired", inst->cleanupEventFired);
  JFIELD_I32(json, &first, "mask_index", inst->maskIndex);
  JFIELD_I32(json, &first, "sprite_index", inst->spriteIndex);
  JFIELD_F32(json, &first, "image_speed", inst->imageSpeed);
  JFIELD_F32(json, &first, "image_index", inst->imageIndex);
  JFIELD_F32(json, &first, "image_xscale", inst->imageXscale);
  JFIELD_F32(json, &first, "image_yscale", inst->imageYscale);
  JFIELD_F32(json, &first, "image_alpha", inst->imageAlpha);
  JFIELD_F64(json, &first, "image_angle", inst->imageAngle);
  JFIELD_U32(json, &first, "image_blend", inst->imageBlend);
  JFIELD_I32(json, &first, "depth", inst->depth);
  JFIELD_I32(json, &first, "layer", inst->layer);
  JFIELD_F32(json, &first, "speed", inst->speed);
  JFIELD_F32(json, &first, "direction", inst->direction);
  JFIELD_F32(json, &first, "hspeed", inst->hspeed);
  JFIELD_F32(json, &first, "vspeed", inst->vspeed);
  JFIELD_F32(json, &first, "friction", inst->friction);
  JFIELD_F32(json, &first, "gravity", inst->gravity);
  JFIELD_F32(json, &first, "gravity_direction", inst->gravityDirection);
  jo_key(json, &first, "physics_contact");
  write_f32_array(json, inst->physicsContact, 5);
  JFIELD_I32(json, &first, "path_index", inst->pathIndex);
  JFIELD_F32(json, &first, "path_position", inst->pathPosition);
  JFIELD_F32(json, &first, "path_position_previous",
             inst->pathPositionPrevious);
  JFIELD_F32(json, &first, "path_speed", inst->pathSpeed);
  JFIELD_F32(json, &first, "path_scale", inst->pathScale);
  JFIELD_F32(json, &first, "path_orientation", inst->pathOrientation);
  JFIELD_I32(json, &first, "path_end_action", inst->pathEndAction);
  JFIELD_F32(json, &first, "path_xstart", inst->pathXStart);
  JFIELD_F32(json, &first, "path_ystart", inst->pathYStart);
  jo_key(json, &first, "alarm");
  write_i32_array(json, inst->alarm, 12);
  JFIELD_I32(json, &first, "timeline_index", inst->timelineIndex);
  JFIELD_F32(json, &first, "timeline_position", inst->timelinePosition);
  JFIELD_F32(json, &first, "timeline_speed", inst->timelineSpeed);
  JFIELD_BOOL(json, &first, "timeline_loop", inst->timelineLoop);
  JFIELD_BOOL(json, &first, "timeline_running", inst->timelineRunning);
  jo_key(json, &first, "self_vars");
  jo_char(json, '[');
  for (uint32_t i = 0; i < inst->selfVarCount; i++) {
    if (i != 0)
      jo_char(json, ',');
    write_self_var(json, &inst->selfVars[i]);
  }
  jo_char(json, ']');
  jo_char(json, '}');
}

static void write_grph(JsonOut *json, const VssnapGrph *grph) {
  bool first = true;
  jo_char(json, '{');
  JFIELD_U32(json, &first, "string_count", grph->stringCount);
  JFIELD_U32(json, &first, "array_count", grph->arrayCount);
  JFIELD_U32(json, &first, "method_count", grph->methodCount);
  JFIELD_U32(json, &first, "struct_count", grph->structCount);
  JFIELD_U32(json, &first, "instance_count", grph->instanceCount);

  jo_key(json, &first, "strings");
  jo_char(json, '[');
  for (uint32_t i = 0; i < grph->stringCount; i++) {
    if (i != 0)
      jo_char(json, ',');
    bool stringFirst = true;
    jo_char(json, '{');
    JFIELD_U32(json, &stringFirst, "length", grph->strings[i].length);
    jo_key(json, &stringFirst, "utf8");
    jo_string_len(json, grph->strings[i].bytes, grph->strings[i].length);
    jo_char(json, '}');
  }
  jo_char(json, ']');

  jo_key(json, &first, "arrays");
  jo_char(json, '[');
  for (uint32_t i = 0; i < grph->arrayCount; i++) {
    if (i != 0)
      jo_char(json, ',');
    const VssnapWireArray *array = &grph->arrays[i];
    bool arrayFirst = true;
    jo_char(json, '{');
    JFIELD_U32(json, &arrayFirst, "type", array->type);
    JFIELD_U32(json, &arrayFirst, "owner_kind", array->ownerKind);
    JFIELD_U32(json, &arrayFirst, "row_count", array->rowCount);
    jo_key(json, &arrayFirst, "row_lengths");
    write_u32_array(json, array->rowLengths, array->rowCount);
    JFIELD_U64(json, &arrayFirst, "cell_count", array->cellCount);
    jo_key(json, &arrayFirst, "cells");
    write_rvalue_array(json, array->cells, array->cellCount);
    jo_char(json, '}');
  }
  jo_char(json, ']');

  jo_key(json, &first, "methods");
  jo_char(json, '[');
  for (uint32_t i = 0; i < grph->methodCount; i++) {
    if (i != 0)
      jo_char(json, ',');
    const VssnapWireMethod *method = &grph->methods[i];
    bool methodFirst = true;
    jo_char(json, '{');
    JFIELD_U32(json, &methodFirst, "kind", method->kind);
    JFIELD_I32(json, &methodFirst, "code_index", method->codeIndex);
    JFIELD_I32(json, &methodFirst, "bound_instance_id",
               method->boundInstanceId);
    JFIELD_U32(json, &methodFirst, "name_length", method->nameLength);
    JFIELD_STR(json, &methodFirst, "name", method->name);
    jo_char(json, '}');
  }
  jo_char(json, ']');

  jo_key(json, &first, "structs");
  jo_char(json, '[');
  for (uint32_t i = 0; i < grph->structCount; i++) {
    if (i != 0)
      jo_char(json, ',');
    write_wire_instance(json, &grph->structs[i]);
  }
  jo_char(json, ']');

  jo_key(json, &first, "instances");
  jo_char(json, '[');
  for (uint32_t i = 0; i < grph->instanceCount; i++) {
    if (i != 0)
      jo_char(json, ',');
    write_wire_instance(json, &grph->instances[i]);
  }
  jo_char(json, ']');
  jo_char(json, '}');
}

static void write_graph_ref_array(JsonOut *json, const VssnapGraphRef *refs,
                                  uint32_t count) {
  jo_char(json, '[');
  for (uint32_t i = 0; i < count; i++) {
    if (i != 0)
      jo_char(json, ',');
    write_graph_ref(json, refs[i]);
  }
  jo_char(json, ']');
}

static void write_inst(JsonOut *json, const VssnapInst *inst) {
  bool first = true;
  jo_char(json, '{');
  JFIELD_U32(json, &first, "instance_count", inst->instanceCount);
  JFIELD_U32(json, &first, "struct_instance_count", inst->structInstanceCount);
  JFIELD_U32(json, &first, "static_entry_count", inst->staticEntryCount);
  JFIELD_U32(json, &first, "dynamic_var_count", inst->dynamicVarCount);
  JFIELD_U32(json, &first, "disabled_object_count", inst->disabledObjectCount);
  jo_key(json, &first, "instances");
  write_graph_ref_array(json, inst->instances, inst->instanceCount);
  jo_key(json, &first, "struct_instances");
  write_graph_ref_array(json, inst->structInstances, inst->structInstanceCount);
  jo_key(json, &first, "global_scope_instance");
  write_graph_ref(json, inst->globalScopeInstance);

  jo_key(json, &first, "static_entries");
  jo_char(json, '[');
  for (uint32_t i = 0; i < inst->staticEntryCount; i++) {
    if (i != 0)
      jo_char(json, ',');
    bool entryFirst = true;
    jo_char(json, '{');
    JFIELD_I32(json, &entryFirst, "code_index",
               inst->staticEntries[i].codeIndex);
    JFIELD_BOOL(json, &entryFirst, "static_initialized",
                inst->staticEntries[i].staticInitialized);
    jo_key(json, &entryFirst, "static_struct");
    write_graph_ref(json, inst->staticEntries[i].staticStruct);
    jo_char(json, '}');
  }
  jo_char(json, ']');

  JFIELD_I32(json, &first, "base_dynamic_var_id", inst->baseDynamicVarID);
  JFIELD_I32(json, &first, "next_dynamic_var_id", inst->nextDynamicVarID);
  jo_key(json, &first, "dynamic_vars");
  jo_char(json, '[');
  for (uint32_t i = 0; i < inst->dynamicVarCount; i++) {
    if (i != 0)
      jo_char(json, ',');
    bool varFirst = true;
    jo_char(json, '{');
    JFIELD_I32(json, &varFirst, "var_id", inst->dynamicVars[i].varId);
    JFIELD_U32(json, &varFirst, "name_length", inst->dynamicVars[i].nameLength);
    JFIELD_STR(json, &varFirst, "name", inst->dynamicVars[i].name);
    jo_char(json, '}');
  }
  jo_char(json, ']');

  jo_key(json, &first, "disabled_objects");
  jo_char(json, '[');
  for (uint32_t i = 0; i < inst->disabledObjectCount; i++) {
    if (i != 0)
      jo_char(json, ',');
    bool objFirst = true;
    jo_char(json, '{');
    JFIELD_U32(json, &objFirst, "key_length",
               inst->disabledObjects[i].keyLength);
    JFIELD_STR(json, &objFirst, "key", inst->disabledObjects[i].key);
    JFIELD_U32(json, &objFirst, "value", inst->disabledObjects[i].value);
    jo_char(json, '}');
  }
  jo_char(json, ']');

  JFIELD_U32(json, &first, "current_array_owner_kind",
             inst->currentArrayOwnerKind);
  JFIELD_U64(json, &first, "current_array_owner_token",
             inst->currentArrayOwnerToken);
  JFIELD_BOOL(json, &first, "action_relative_flag", inst->actionRelativeFlag);
  JFIELD_BOOL(json, &first, "paused", inst->paused);
  JFIELD_BOOL(json, &first, "app_surface_enabled", inst->appSurfaceEnabled);
  JFIELD_BOOL(json, &first, "app_surface_auto_draw", inst->appSurfaceAutoDraw);
  JFIELD_BOOL(json, &first, "using_app_surface", inst->usingAppSurface);
  JFIELD_I32(json, &first, "application_width", inst->applicationWidth);
  JFIELD_I32(json, &first, "application_height", inst->applicationHeight);
  JFIELD_I32(json, &first, "old_application_width", inst->oldApplicationWidth);
  JFIELD_I32(json, &first, "old_application_height",
             inst->oldApplicationHeight);
  JFIELD_F64(json, &first, "score", inst->score);
  JFIELD_F64(json, &first, "lives", inst->lives);
  JFIELD_F64(json, &first, "health", inst->health);
  JFIELD_F64(json, &first, "mp_pot_maxrot", inst->mpPotMaxrot);
  JFIELD_F64(json, &first, "mp_pot_step", inst->mpPotStep);
  JFIELD_F64(json, &first, "mp_pot_ahead", inst->mpPotAhead);
  JFIELD_BOOL(json, &first, "mp_pot_on_spot", inst->mpPotOnSpot);
  JFIELD_BOOL(json, &first, "date_time_local", inst->dateTimeLocal);
  JFIELD_F64(json, &first, "math_epsilon", inst->mathEpsilon);
  JFIELD_BOOL(json, &first, "collision_compatibility_mode",
              inst->collisionCompatibilityMode);
  JFIELD_I32(json, &first, "gui_width", inst->guiWidth);
  JFIELD_I32(json, &first, "gui_height", inst->guiHeight);
  JFIELD_I32(json, &first, "current_cursor", inst->currentCursor);
  JFIELD_I32(json, &first, "cursor_sprite", inst->cursorSprite);
  JFIELD_I32(json, &first, "cursor_sprite_subimage",
             inst->cursorSpriteSubimage);
  JFIELD_BOOL(json, &first, "window_title_present", inst->windowTitlePresent);
  JFIELD_U32(json, &first, "window_title_length", inst->windowTitleLength);
  if (inst->windowTitlePresent)
    JFIELD_STR(json, &first, "window_title", inst->windowTitle);
  JFIELD_BOOL(json, &first, "draw_enabled", inst->drawEnabled);
  JFIELD_BOOL(json, &first, "force_draw_depth", inst->forceDrawDepth);
  JFIELD_I32(json, &first, "forced_depth", inst->forcedDepth);
  JFIELD_BOOL(json, &first, "apply_offset_for_primitives",
              inst->applyOffsetForPrimitives);
  jo_key(json, &first, "surface_stack");
  write_i32_array(json, inst->surfaceStack, VSSNAP_INST_SURFACE_STACK_LEN);
  JFIELD_I32(json, &first, "async_load_map_id", inst->asyncLoadMapId);
  JFIELD_I32(json, &first, "event_data_map_id", inst->eventDataMapId);
  JFIELD_I32(json, &first, "async_buffer_next_request_id",
             inst->asyncBufferNextRequestId);
  JFIELD_I32(json, &first, "xbox_async_id_counter", inst->xboxAsyncIdCounter);
  JFIELD_I32(json, &first, "next_call_later_id", inst->nextCallLaterId);
  JFIELD_I32(json, &first, "os_type", inst->osType);
  JFIELD_BOOL(json, &first, "debug_mode", inst->debugMode);
  JFIELD_F32(json, &first, "free_cam_pan_x", inst->freeCamPanX);
  JFIELD_F32(json, &first, "free_cam_pan_y", inst->freeCamPanY);
  JFIELD_F32(json, &first, "free_cam_zoom", inst->freeCamZoom);
  JFIELD_I32(json, &first, "application_surface_id",
             inst->applicationSurfaceId);
  JFIELD_BOOL(json, &first, "audio_output_suppressed",
              inst->audioOutputSuppressed);
  JFIELD_U32(json, &first, "observed_randomize_seed_count",
             inst->observedRandomizeSeedCount);
  JFIELD_BOOL(json, &first, "game_start_fired", inst->gameStartFired);
  JFIELD_I32(json, &first, "frame_count", inst->frameCount);
  JFIELD_U32(json, &first, "next_instance_id", inst->nextInstanceId);
  JFIELD_I32(json, &first, "pending_room", inst->pendingRoom);
  jo_char(json, '}');
}

#include "snapshot/vssnap_json_chunks.inc"
#include "snapshot/vssnap_json_render.inc"
