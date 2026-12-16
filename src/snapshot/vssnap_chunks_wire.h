#ifndef BUTTERSCOTCH_SNAPSHOT_VSSNAP_CHUNKS_WIRE_H
#define BUTTERSCOTCH_SNAPSHOT_VSSNAP_CHUNKS_WIRE_H

/*
 * Semantic chunk wire structs for DSCR/FILE/TIME/INPT/ROOM/VSPC.
 * This header is included by vssnap_wire.h after the generic RValue/ref and
 * cursor types exist. It intentionally remains engine-independent.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===[ DSCR logical wire schema (schema version 1) ]===
 * DSCR covers the six explicit ds pools, GML buffers, and mp grids in exact
 * pool-slot order. dsList/Queue/Stack/Priority/Grid tombstones have a freed
 * flag and carry no items/cells; dsMapPool has no freed flag at all: each
 * slot is simply an exact stb_ds table-order entry list, so a zero-entry slot
 * means empty-or-destroyed exactly as the runner does. Decode is strict about
 * duplicate map keys, invalid booleans, malformed dimensions, trailing bytes,
 * buffer invariants, and resource fences.
 */
#define VSSNAP_DSCR_WIRE_VERSION 1u
#define VSSNAP_DSCR_MAX_POOL_SLOTS (UINT32_C(1024) * UINT32_C(1024))
#define VSSNAP_DSCR_MAX_DECODE_MEMORY_BYTES                                    \
  (UINT64_C(64) * UINT64_C(1024) * UINT64_C(1024))
#define VSSNAP_DSCR_DECODE_RVALUE_COST_BYTES UINT64_C(48)

typedef struct {
  uint8_t freed;
  uint32_t itemCount;
  VssnapWireRValue *items;
} VssnapDscrRValuePoolSlot;

typedef struct {
  double depth;
  VssnapWireRValue item;
} VssnapDscrDsPriorityItem;

typedef struct {
  uint8_t freed;
  uint32_t itemCount;
  VssnapDscrDsPriorityItem *items;
} VssnapDscrDsPrioritySlot;

typedef struct {
  uint8_t freed;
  int32_t width;
  int32_t height;
  uint64_t cellCount;
  VssnapWireRValue *cells;
} VssnapDscrDsGridSlot;

typedef struct {
  uint32_t keyLength;
  char *key; /* NUL-terminated in memory; wire bytes never contain NUL. */
  VssnapWireRValue value;
} VssnapDscrDsMapEntry;

typedef struct {
  uint32_t entryCount;
  VssnapDscrDsMapEntry *entries;
} VssnapDscrDsMapSlot;

typedef struct {
  uint8_t isValid;
  int32_t size;
  int32_t position;
  int32_t usedSize;
  int32_t alignment;
  int32_t type;
  uint64_t byteLength;
  uint8_t *bytes;
} VssnapDscrBufferSlot;

typedef struct {
  uint8_t inUse;
  double left;
  double top;
  int32_t hcells;
  int32_t vcells;
  double cellWidth;
  double cellHeight;
  uint64_t cellCount;
  uint8_t *cells;
} VssnapDscrMpGridSlot;

typedef struct {
  uint32_t dsListCount;
  uint32_t dsQueueCount;
  uint32_t dsStackCount;
  uint32_t dsPriorityCount;
  uint32_t dsGridCount;
  uint32_t dsMapCount;
  uint32_t bufferCount;
  uint32_t mpGridCount;
  VssnapDscrRValuePoolSlot *dsLists;
  VssnapDscrRValuePoolSlot *dsQueues;
  VssnapDscrRValuePoolSlot *dsStacks;
  VssnapDscrDsPrioritySlot *dsPriorities;
  VssnapDscrDsGridSlot *dsGrids;
  VssnapDscrDsMapSlot *dsMaps;
  VssnapDscrBufferSlot *buffers;
  VssnapDscrMpGridSlot *mpGrids;
} VssnapDscr;

/* ===[ FILE logical wire schema (schema version 1) ]===
 * FILE owns exact IniFile insertion order for both currentIni and cachedIni.
 * Paths live here, not in INST. cachedIni is never dirty. Strings are valid
 * UTF-8, counted without a terminator, and may not contain embedded NULs.
 */
#define VSSNAP_FILE_WIRE_VERSION 1u
#define VSSNAP_FILE_MAX_DECODE_MEMORY_BYTES                                    \
  (UINT64_C(16) * UINT64_C(1024) * UINT64_C(1024))

typedef struct {
  uint32_t keyLength;
  char *key;
  uint32_t valueLength;
  char *value;
} VssnapFileIniKey;

typedef struct {
  uint32_t nameLength;
  char *name;
  uint32_t keyCount;
  VssnapFileIniKey *keys;
} VssnapFileIniSection;

typedef struct {
  uint32_t sectionCount;
  VssnapFileIniSection *sections;
} VssnapFileIni;

typedef struct {
  uint8_t present;
  uint8_t dirty;
  uint8_t pathPresent;
  uint32_t pathLength;
  char *path;
  VssnapFileIni ini;
} VssnapFileIniState;

typedef struct {
  VssnapFileIniState current;
  VssnapFileIniState cached;
} VssnapFile;

/* ===[ TIME logical wire schema (schema version 1) ]===
 * TIME owns the logical time base and complete RNG provenance. All floating
 * fields are required finite; capture of NaN or +/-Inf is a hard failure.
 */
#define VSSNAP_TIME_WIRE_VERSION 1u
#define VSSNAP_TIME_RANDOM_STATE_COUNT 16u

typedef struct {
  double deltaTime;
  double osTimeMs;
  uint64_t sessionTimeNanos;
  uint32_t randomState[VSSNAP_TIME_RANDOM_STATE_COUNT];
  uint32_t randomIndex;
  uint32_t initialRandomSeed;
  uint8_t randomizeEntropyEnabled;
  double gameSpeedOverride;
  double fps;
  double fpsReal;
} VssnapTime;

/* ===[ INPT logical wire schema (schema version 1) ]===
 * INPT is the persistent+boundary keyboard/mouse/gamepad state. Bool arrays
 * are encoded byte-for-byte as 0/1 and strings are counted valid UTF-8.
 */
#define VSSNAP_INPT_WIRE_VERSION 1u
#define VSSNAP_INPT_KEY_COUNT 256u
#define VSSNAP_INPT_MOUSE_BUTTON_COUNT 5u
#define VSSNAP_INPT_GAMEPAD_COUNT 16u
#define VSSNAP_INPT_GAMEPAD_BUTTON_COUNT 17u
#define VSSNAP_INPT_GAMEPAD_AXIS_COUNT 4u
#define VSSNAP_INPT_KEYBOARD_STRING_CAP 1024u
#define VSSNAP_INPT_GAMEPAD_DESCRIPTION_CAP 256u
#define VSSNAP_INPT_GAMEPAD_GUID_CAP 64u

typedef struct {
  uint8_t keyDown[VSSNAP_INPT_KEY_COUNT];
  uint8_t keyPressed[VSSNAP_INPT_KEY_COUNT];
  uint8_t keyReleased[VSSNAP_INPT_KEY_COUNT];
  int32_t keyMap[VSSNAP_INPT_KEY_COUNT];
  int32_t lastKey;
  int32_t lastNonSaveStateKey;
  uint8_t lastChar[2];
  uint32_t stringLength;
  char *string;
} VssnapInptKeyboard;

typedef struct {
  double screenX;
  double screenY;
  double normalizedX;
  double normalizedY;
  double roomX;
  double roomY;
  uint8_t buttonDown[VSSNAP_INPT_MOUSE_BUTTON_COUNT];
  uint8_t buttonPressed[VSSNAP_INPT_MOUSE_BUTTON_COUNT];
  uint8_t buttonReleased[VSSNAP_INPT_MOUSE_BUTTON_COUNT];
  uint8_t wheelUp;
  uint8_t wheelDown;
  int32_t currentButton;
  int32_t lastButton;
} VssnapInptMouse;

typedef struct {
  uint8_t connectedPrev;
  uint8_t connected;
  int32_t jid;
  uint32_t descriptionLength;
  char *description;
  uint32_t guidLength;
  char *guid;
  uint8_t buttonDownPrev[VSSNAP_INPT_GAMEPAD_BUTTON_COUNT];
  uint8_t buttonDown[VSSNAP_INPT_GAMEPAD_BUTTON_COUNT];
  uint8_t buttonPressed[VSSNAP_INPT_GAMEPAD_BUTTON_COUNT];
  uint8_t buttonReleased[VSSNAP_INPT_GAMEPAD_BUTTON_COUNT];
  float buttonValue[VSSNAP_INPT_GAMEPAD_BUTTON_COUNT];
  float axisValue[VSSNAP_INPT_GAMEPAD_AXIS_COUNT];
  float deadzone;
  float triggerThreshold;
} VssnapInptGamepad;

typedef struct {
  VssnapInptKeyboard keyboard;
  VssnapInptMouse mouse;
  int32_t connectedCount;
  VssnapInptGamepad gamepads[VSSNAP_INPT_GAMEPAD_COUNT];
} VssnapInpt;

/* ===[ ROOM logical wire schema (schema version 1) ]===
 * ROOM owns runtime layer order and room-scoped visual/camera state. Legacy
 * tiles and tilemaps carry full payload copies plus a typed rebind key for
 * borrowed identity: (roomIndex, layerId, elementIndex). Dead instance ids
 * are legal and carry instanceLive=0 rather than failing capture.
 */
#define VSSNAP_ROOM_WIRE_VERSION 1u
#define VSSNAP_ROOM_MAX_DECODE_MEMORY_BYTES                                    \
  (UINT64_C(64) * UINT64_C(1024) * UINT64_C(1024))
#define VSSNAP_ROOM_VIEW_COUNT 8u
#define VSSNAP_ROOM_DEFAULT_CAMERA_COUNT 8u
#define VSSNAP_ROOM_USER_CAMERA_COUNT 56u
#define VSSNAP_ROOM_BACKGROUND_COUNT 8u

typedef enum {
  VSSNAP_ROOM_SPRITE_NAME_NULL = 0,
  VSSNAP_ROOM_SPRITE_NAME_BORROWED = 1
} VssnapRoomSpriteNameKind;

/* Tile provenance tri-state (replaces the Phase-1-draft tileOwned bit). The
 * runtime distinguishes borrowed parsed tiles, dynamic layer_tile_create
 * tiles, and owned persist-time deep copies of parsed tiles; restore needs
 * the exact kind. Invariants: dynamic implies owned; borrowed implies not
 * owned; values outside 0-2 are malformed. */
typedef enum {
  VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED = 0,
  VSSNAP_ROOM_TILE_PROVENANCE_OWNED_DYNAMIC = 1,
  VSSNAP_ROOM_TILE_PROVENANCE_OWNED_PERSISTED_PARSED = 2
} VssnapRoomTileProvenance;

typedef struct {
  uint8_t present;
  int32_t roomIndex;
  uint32_t layerId;
  uint32_t elementIndex;
} VssnapRoomRebind;

typedef struct {
  uint8_t enabled;
  int32_t portX;
  int32_t portY;
  int32_t portWidth;
  int32_t portHeight;
  int32_t cameraId;
  int32_t surfaceId;
} VssnapRoomView;

typedef struct {
  uint8_t allocated;
  float viewX;
  float viewY;
  int32_t viewWidth;
  int32_t viewHeight;
  uint32_t borderX;
  uint32_t borderY;
  int32_t speedX;
  int32_t speedY;
  int32_t objectId;
  float viewAngle;
  float viewMatrix[16];
  float projectionMatrix[16];
} VssnapRoomCamera;

typedef struct {
  uint8_t visible;
  uint8_t foreground;
  int32_t backgroundIndex;
  float x;
  float y;
  uint8_t tileX;
  uint8_t tileY;
  float speedX;
  float speedY;
  float xScale;
  float yScale;
  uint8_t stretch;
  float alpha;
} VssnapRoomBackground;

typedef struct {
  int32_t depth;
  uint8_t visible;
  float offsetX;
  float offsetY;
} VssnapRoomTileLayer;

typedef struct {
  int32_t spriteIndex;
  uint8_t visible;
  uint8_t hTiled;
  uint8_t vTiled;
  uint8_t stretch;
  float xScale;
  float yScale;
  uint32_t blend;
  float alpha;
  float xOffset;
  float yOffset;
  int32_t imageIndex;
} VssnapRoomBackgroundElement;

typedef struct {
  uint8_t nameKind;
  VssnapRoomRebind nameRebind;
  int32_t spriteIndex;
  int32_t x;
  int32_t y;
  float scaleX;
  float scaleY;
  uint32_t color;
  float animationSpeed;
  uint32_t animationSpeedType;
  float frameIndex;
  float rotation;
} VssnapRoomSpriteElement;

typedef struct {
  int32_t x;
  int32_t y;
  uint8_t useSpriteDefinition;
  int32_t backgroundDefinition;
  int32_t sourceX;
  int32_t sourceY;
  uint32_t width;
  uint32_t height;
  int32_t tileDepth;
  uint32_t instanceID;
  float scaleX;
  float scaleY;
  uint32_t color;
  float alpha;
} VssnapRoomTile;

typedef struct {
  VssnapRoomRebind rebind;
  int32_t backgroundIndex;
  uint32_t tilesX;
  uint32_t tilesY;
  uint64_t cellCount;
  uint32_t *tileData;
} VssnapRoomTilemapData;

typedef struct {
  uint32_t id;
  uint8_t type; /* exact GML layerelementtype_* value: 1/2/4/5/7. */
  uint8_t visible;
  float alpha;
  uint32_t blend;
  uint8_t backgroundPresent;
  VssnapRoomBackgroundElement background;
  uint8_t spritePresent;
  VssnapRoomSpriteElement sprite;
  uint8_t tilePresent;
  uint8_t
      tileProvenance; /* VssnapRoomTileProvenance; 0 for non-tile elements */
  VssnapRoomRebind tileRebind;
  VssnapRoomTile tile;
  uint8_t tilemapPresent;
  VssnapRoomTilemapData tilemap;
  int32_t instanceId;
  uint8_t instanceLive;
} VssnapRoomElement;

typedef struct {
  uint32_t id;
  int32_t depth;
  uint32_t drawOrder;
  uint8_t automaticDepth;
  uint8_t visible;
  float xOffset;
  float yOffset;
  float hSpeed;
  float vSpeed;
  uint8_t dynamic;
  uint32_t dynamicNameLength;
  char *dynamicName;
  int32_t beginScript;
  int32_t endScript;
  int32_t shaderIndex;
  uint32_t elementCount;
  VssnapRoomElement *elements;
} VssnapRoomRuntimeLayer;

typedef struct {
  uint32_t roomIndex;
  uint32_t backgroundColor;
  uint8_t drawBackgroundColor;
  uint8_t viewsEnabled;
  uint32_t tileLayerCount;
  VssnapRoomTileLayer *tileLayers;
  uint32_t runtimeLayerCount;
  VssnapRoomRuntimeLayer *runtimeLayers;
  uint32_t instanceCount;
  VssnapGraphRef *instances; /* all INSTANCE refs */
  VssnapRoomView views[VSSNAP_ROOM_VIEW_COUNT];
  VssnapRoomBackground backgrounds[VSSNAP_ROOM_BACKGROUND_COUNT];
  VssnapRoomCamera defaultCameras[VSSNAP_ROOM_DEFAULT_CAMERA_COUNT];
} VssnapRoomSavedState;

typedef struct {
  int32_t currentRoomIndex;
  int32_t currentRoomOrderPosition;
  uint32_t backgroundColor;
  uint8_t drawBackgroundColor;
  uint8_t viewsEnabled;
  uint32_t nextLayerId;
  uint32_t nextLayerDrawOrder;
  uint32_t tileLayerCount;
  VssnapRoomTileLayer *tileLayers; /* canonical ascending depth */
  uint32_t runtimeLayerCount;
  VssnapRoomRuntimeLayer *runtimeLayers; /* exact runner order */
  VssnapRoomView views[VSSNAP_ROOM_VIEW_COUNT];
  VssnapRoomBackground backgrounds[VSSNAP_ROOM_BACKGROUND_COUNT];
  VssnapRoomCamera defaultCameras[VSSNAP_ROOM_DEFAULT_CAMERA_COUNT];
  VssnapRoomCamera userCameras[VSSNAP_ROOM_USER_CAMERA_COUNT];
  VssnapRoomCamera surfaceCamera;
  VssnapRoomCamera guiCamera;
  uint32_t savedRoomCount;
  VssnapRoomSavedState *savedRooms;
} VssnapRoom;

/* ===[ VSPC logical wire schema (schema version 1) ]=== */
#define VSSNAP_VSPC_WIRE_VERSION 1u
#define VSSNAP_VSPC_WIRE_SIZE 33u

typedef struct {
  uint8_t present;
  uint8_t sha256[32];
} VssnapVspc;

/* ===[ SURF logical wire schema (schema version 1) ]===
 * SURF is the surface slot table. The payload has no embedded wire-version
 * field: the container directory schemaVersion is authoritative. Payload
 * layout is little-endian u32 slotCount, i32 applicationSurfaceId, then
 * slotCount fixed records in ascending slot-index order. Each record is u32
 * surfaceId, u32 width, u32 height, u64 pixelPayloadLength, u8 present, u8
 * hasPixels, u8 mode, immediately followed by that slot's pixelPayloadLength
 * payload bytes. Mode 0 is metadata-only: live slots carry no pixels.
 * Mode 1 is uncompressed top-down RGBA8 pixels: a live mode-1 slot requires
 * hasPixels == 1 and pixelPayloadLength == width*height*4 exactly.
 * Dead slots (present == 0) are tombstones and encode zero width, height,
 * hasPixels, mode and pixelPayloadLength in every era.
 * Decode enforces a cumulative pixel byte cap across the whole table so a
 * hostile artifact cannot exhaust memory through many small records.
 */
#define VSSNAP_SURF_WIRE_VERSION 1u
#define VSSNAP_SURF_MAX_SLOTS 65536u
#define VSSNAP_SURF_MODE_METADATA_ONLY 0u
#define VSSNAP_SURF_MODE_PIXEL_RGBA8 1u
#define VSSNAP_SURF_MAX_DECODE_PIXEL_BYTES                                     \
  UINT64_C(67108864) /* 64 MiB cumulative */

typedef struct {
  uint32_t surfaceId;
  uint32_t width;
  uint32_t height;
  uint64_t pixelPayloadLength;
  uint8_t present;
  uint8_t hasPixels;
  uint8_t mode;
  /* Owned pixel payload of exactly pixelPayloadLength bytes, NULL whenever
   * pixelPayloadLength is zero. Only ever populated for live mode-1 slots. */
  uint8_t *pixels;
} VssnapSurfSlot;

typedef struct {
  uint32_t slotCount;
  int32_t applicationSurfaceId;
  VssnapSurfSlot *slots;
} VssnapSurf;

/* ===[ AUDI logical wire schema (schema version 1) ]===
 * AUDI is the semantic audio state table. The payload has no embedded
 * wire-version field: the container directory schemaVersion is authoritative.
 * Layout is little-endian u32 voiceCount, u32 groupCount, u64
 * loadedAudioGroupMask, i32 nextInstanceCounter, i32 lastMusicInstance, f32
 * listenerX/Y/Z, f32 listenerGains[4], f32 requestedMasterGain, then
 * voiceCount voice records in captured order, then groupCount 5-float group
 * gain tuples. Voice records are i32 instanceId, i32 soundIndex, f32
 * positionSeconds, u8 playing, u8 looping, f32 gain, f32 pitch, and the four
 * fade fields. Stream voices are outside this schema in the initial era.
 */
#define VSSNAP_AUDI_WIRE_VERSION 1u
#define VSSNAP_AUDI_LISTENER_COUNT 4u
#define VSSNAP_AUDI_MAX_VOICES 1024u
#define VSSNAP_AUDI_MAX_GROUPS 64u
#define VSSNAP_AUDI_MAX_DECODE_BYTES (UINT64_C(1024) * UINT64_C(1024))
#define VSSNAP_AUDI_INSTANCE_ID_BASE 100000
#define VSSNAP_AUDI_STREAM_INDEX_BASE 300000

typedef struct {
  int32_t instanceId;
  int32_t soundIndex;
  float positionSeconds;
  uint8_t playing;
  uint8_t looping;
  float gain;
  float pitch;
  float fadeStartGain;
  float fadeTargetGain;
  float fadeTimeRemainingSeconds;
  float fadeTotalTimeSeconds;
} VssnapAudiVoice;

typedef struct {
  float current;
  float start;
  float target;
  float timeRemaining;
  float totalTime;
} VssnapAudiGroupGain;

typedef struct {
  uint32_t voiceCount;
  uint32_t groupCount;
  uint64_t loadedAudioGroupMask;
  int32_t nextInstanceCounter;
  int32_t lastMusicInstance;
  float listenerX;
  float listenerY;
  float listenerZ;
  float listenerGains[VSSNAP_AUDI_LISTENER_COUNT];
  float requestedMasterGain;
  VssnapAudiVoice *voices;
  VssnapAudiGroupGain *groupGains;
} VssnapAudi;

/* ===[ RNDR logical wire schema (schema version 1) ]===
 * RNDR carries GML-visible draw state plus backend-independent GPU state as
 * one fixed 408-byte record with no embedded wire-version field (the
 * container directory schemaVersion is authoritative). All multi-byte fields
 * are little-endian at the exact offsets the codec pins; matrices are five
 * column-major 4x4 float blocks in VIEW, PROJECTION, WORLD, WORLD_VIEW,
 * WORLD_VIEW_PROJECTION order. currentShader admits exactly -1 in this
 * phase: shader restoration is out of scope, so any other value is wire
 * corruption. Booleans are exactly 0/1; every float must be finite.
 * Enum-valued fields fail closed outside their canonical GML contract ranges:
 * drawHalign/drawValign 0..2, blendMode -1..5, blend factors 1..11, and
 * blendEquation 1..5.
 */
#define VSSNAP_RNDR_WIRE_VERSION 1u
#define VSSNAP_RNDR_WIRE_SIZE 408u
#define VSSNAP_RNDR_MATRIX_COUNT 5u

typedef struct {
  uint32_t drawColor;
  float drawAlpha;
  int32_t drawFont;
  int32_t drawHalign;
  int32_t drawValign;
  int32_t circlePrecision;
  float gmlMatrices[VSSNAP_RNDR_MATRIX_COUNT][16];
  int32_t currentShader;
  uint8_t texFilter;
  int32_t cameraCurrent;
  float drawDepth;
  uint8_t legacyTextureCoordinates;
  uint8_t blendEnable;
  int32_t blendMode;
  int32_t blendSFactor;
  int32_t blendDFactor;
  int32_t blendSFactorAlpha;
  int32_t blendDFactorAlpha;
  int32_t blendEquation;
  uint8_t colorWriteR;
  uint8_t colorWriteG;
  uint8_t colorWriteB;
  uint8_t colorWriteA;
  uint8_t alphaTestEnable;
  float alphaTestRef;
  uint8_t fogEnable;
  uint32_t fogColor;
  float fogStart;
  float fogEnd;
  uint8_t depthTestEnable;
  uint8_t depthWriteEnable;
  uint8_t depthCullEnable;
} VssnapRndr;

/* semanticFeatureFlags feature bits. Bit 0: SURF chunk present. Bit 1: SURF
 * carries mode-1 pixels (requires bit 0). Bit 2: RNDR chunk present. Bit 3:
 * AUDI chunk present. All other bits are unassigned provenance noise and
 * stay accepted; validation is coherence-only, never unknown-bit
 * rejection. */
#define VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA UINT64_C(0x0000000000000001)
#define VSSNAP_SEMANTIC_FEATURE_SURFACE_PIXELS UINT64_C(0x0000000000000002)
#define VSSNAP_SEMANTIC_FEATURE_RENDER_STATE UINT64_C(0x0000000000000004)
#define VSSNAP_SEMANTIC_FEATURE_AUDIO_STATE UINT64_C(0x0000000000000008)

/* ===[ DIGS logical wire schema (schema version 1) ]===
 * DIGS is a fixed table of independently domain-separated SHA-256 channel
 * digests computed over canonical projections of the decoded wire structs.
 * It is oracle/debug metadata, not executable state. The fixed 16-slot table
 * leaves slots 13-15 for the later SURF/AUDI/RNDR semantic channels.
 */
#define VSSNAP_DIGS_WIRE_VERSION 1u
#define VSSNAP_DIGS_CHANNEL_COUNT 16u
#define VSSNAP_DIGS_CHANNEL_PHASE1_MASK UINT32_C(0x00001fff)
#define VSSNAP_DIGS_WIRE_SIZE (16u + (VSSNAP_DIGS_CHANNEL_COUNT * 32u))

typedef enum {
  VSSNAP_DIGS_CHANNEL_GRAPH_OBJECTS = 0,
  VSSNAP_DIGS_CHANNEL_STATICS = 1,
  VSSNAP_DIGS_CHANNEL_DS_POOLS = 2,
  VSSNAP_DIGS_CHANNEL_BUFFERS = 3,
  VSSNAP_DIGS_CHANNEL_MP_GRIDS = 4,
  VSSNAP_DIGS_CHANNEL_RNG = 5,
  VSSNAP_DIGS_CHANNEL_INI = 6,
  VSSNAP_DIGS_CHANNEL_INPUT = 7,
  VSSNAP_DIGS_CHANNEL_ROOM_LAYERS = 8,
  VSSNAP_DIGS_CHANNEL_PERSISTENT_ROOMS = 9,
  VSSNAP_DIGS_CHANNEL_INST_CORE = 10,
  VSSNAP_DIGS_CHANNEL_TIME_BASE = 11,
  VSSNAP_DIGS_CHANNEL_VSPC = 12,
  VSSNAP_DIGS_CHANNEL_SURFACE_FUTURE = 13,
  VSSNAP_DIGS_CHANNEL_AUDIO_FUTURE = 14,
  VSSNAP_DIGS_CHANNEL_RENDERER_FUTURE = 15
} VssnapDigsChannel;

typedef struct {
  uint32_t presentMask;
  uint8_t digests[VSSNAP_DIGS_CHANNEL_COUNT][32];
} VssnapDigs;

typedef struct {
  const VssnapGrph *grph;
  const VssnapInst *inst;
  const VssnapDscr *dscr;
  const VssnapFile *file;
  const VssnapTime *time;
  const VssnapInpt *inpt;
  const VssnapRoom *room;
  const VssnapVspc *vspc;
  /* Era inputs for the conditional channels. The feature flags decide
   * emission, never runtime content: bit 1 (surface pixels) emits channel 13
   * hashing the canonical SURF encode, bit 2 (render state) emits channel 15
   * hashing the canonical RNDR encode. A set bit with a NULL object fails
   * computation closed. Both may stay NULL when neither bit is set. */
  const VssnapSurf *surf;
  const VssnapRndr *rndr;
  const VssnapAudi *audi;
  uint64_t semanticFeatureFlags;
} VssnapDigsSource;

/* Whole-chunk codecs. Decode allocates logical POD objects owned by the
 * caller; release with the matching free function. Decoders are strict:
 * trailing bytes, malformed enum/bool shapes, invalid UTF-8 or embedded NULs,
 * inconsistent counts/pointers, duplicate ds_map keys, noncanonical sorted
 * orders, resource-limit violations, and impossible dimensions fail closed.
 */
const char *vssnap_dscr_validate_wire_shape(const VssnapDscr *dscr);
bool vssnap_dscr_encode_wire(const VssnapDscr *dscr, VssnapWireWriter *writer);
bool vssnap_dscr_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapDscr **outDscr);
bool vssnap_dscr_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapDscr **outDscr, const char **outReason);
void vssnap_dscr_free(VssnapDscr *dscr);

const char *vssnap_file_validate_wire_shape(const VssnapFile *file);
bool vssnap_file_encode_wire(const VssnapFile *file, VssnapWireWriter *writer);
bool vssnap_file_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapFile **outFile);
bool vssnap_file_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapFile **outFile, const char **outReason);
void vssnap_file_free(VssnapFile *file);

const char *vssnap_time_validate_wire_shape(const VssnapTime *timeValue);
bool vssnap_time_encode_wire(const VssnapTime *timeValue,
                             VssnapWireWriter *writer);
bool vssnap_time_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapTime **outTime);
bool vssnap_time_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapTime **outTime, const char **outReason);
void vssnap_time_free(VssnapTime *timeValue);

const char *vssnap_inpt_validate_wire_shape(const VssnapInpt *input);
bool vssnap_inpt_encode_wire(const VssnapInpt *input, VssnapWireWriter *writer);
bool vssnap_inpt_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapInpt **outInput);
bool vssnap_inpt_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapInpt **outInput, const char **outReason);
void vssnap_inpt_free(VssnapInpt *input);

const char *vssnap_room_validate_wire_shape(const VssnapRoom *room);
bool vssnap_room_encode_wire(const VssnapRoom *room, VssnapWireWriter *writer);
bool vssnap_room_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapRoom **outRoom);
bool vssnap_room_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapRoom **outRoom, const char **outReason);
void vssnap_room_free(VssnapRoom *room);

const char *vssnap_vspc_validate_wire_shape(const VssnapVspc *vspc);
bool vssnap_vspc_encode_wire(const VssnapVspc *vspc, VssnapWireWriter *writer);
bool vssnap_vspc_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapVspc **outVspc);
bool vssnap_vspc_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapVspc **outVspc, const char **outReason);
void vssnap_vspc_free(VssnapVspc *vspc);

const char *vssnap_surf_validate_wire_shape(const VssnapSurf *surf);
bool vssnap_surf_encode_wire(const VssnapSurf *surf, VssnapWireWriter *writer);
bool vssnap_surf_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapSurf **outSurf);
bool vssnap_surf_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapSurf **outSurf, const char **outReason);
void vssnap_surf_free(VssnapSurf *surf);

const char *vssnap_audi_validate_wire_shape(const VssnapAudi *audi);
bool vssnap_audi_encode_wire(const VssnapAudi *audi, VssnapWireWriter *writer);
bool vssnap_audi_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapAudi **outAudi);
bool vssnap_audi_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapAudi **outAudi, const char **outReason);
void vssnap_audi_free(VssnapAudi *audi);

const char *vssnap_rndr_validate_wire_shape(const VssnapRndr *rndr);
bool vssnap_rndr_encode_wire(const VssnapRndr *rndr, VssnapWireWriter *writer);
bool vssnap_rndr_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapRndr **outRndr);
bool vssnap_rndr_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapRndr **outRndr, const char **outReason);
void vssnap_rndr_free(VssnapRndr *rndr);

const char *vssnap_digs_validate_wire_shape(const VssnapDigs *digs);
bool vssnap_digs_encode_wire(const VssnapDigs *digs, VssnapWireWriter *writer);
bool vssnap_digs_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapDigs **outDigs);
bool vssnap_digs_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapDigs **outDigs, const char **outReason);
void vssnap_digs_free(VssnapDigs *digs);
bool vssnap_digs_compute(const VssnapDigsSource *source, VssnapDigs *outDigs);

/* Canonical DIGS channel names shared by the snapdump JSON renderer and the
 * engine post-frame sidecar writer. Returns NULL outside the 16-slot table.
 * The names are oracle contract keys; python tests pin them exactly. */
const char *vssnap_digs_channel_name(uint32_t channel);

#ifdef __cplusplus
}
#endif

#endif /* BUTTERSCOTCH_SNAPSHOT_VSSNAP_CHUNKS_WIRE_H */
