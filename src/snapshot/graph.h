#ifndef _BS_SNAPSHOT_GRAPH_H_
#define _BS_SNAPSHOT_GRAPH_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rvalue.h"
#include "snapshot/vssnap_wire.h"

struct VMContext;
struct DataWin;
#ifndef RUNNER_DEFINED
#define RUNNER_DEFINED
typedef struct Runner Runner;
#endif

// ===[ P1b object-graph encoder/decoder ]===
//
// GraphEncoder builds the snapshot-wide GRPH intern tables. Object graph ids
// are dense, zero-based table indexes and are never host addresses. Every
// object-valued RValue emitted through this API is a pure (kind,id) reference;
// object definitions exist only in GRPH.
//
// GraphDecoder bulk-owns every decoded array/method/struct/instance and every
// string allocation nested inside those decoded objects until
// GraphDecoder_free. Root RValues returned by GraphDecoder_decodeRValue are
// different: their malloc-copied strings are owned by the receiving staged
// container, not by the decoder bulk (R3). Do not RValue_free a decoded root,
// array cell, or selfVar slot that contains an array/method/struct before
// GraphDecoder_releaseObjects: normal decRef teardown is not the owner of the
// decoded cyclic graph.
//
// Owned-string mutation contract (M1): never overwrite an owned RVALUE_STRING
// pointer directly; that leaks the old allocation and corrupts ownership
// accounting. Mutate by releasing the old value before installing the
// replacement, for example:
//
//     RValue replacement = RValue_makeOwnedString(safeStrdup("new"));
//     RValue_free(slot);       // releases the old owned string
//     *slot = replacement;
//
// The same release-before-mutation rule applies when replacing a scalar slot.
// Object-valued decoded slots are read-only until GraphDecoder_free because
// object lifetime is bulk-owned.
//
// Ruling R5: a decoded non-owning string that does not point into dataWin->strg
// is promoted to an owned copy (ownsReference=true). A non-owning string that
// does name a dataWin->strg entry remains a weak pointer into that immutable
// donor string table.

typedef enum {
  GRAPH_ERROR_NONE = 0,
  GRAPH_ERROR_INVALID_ARGUMENT,
  GRAPH_ERROR_INVALID_RVALUE,
  GRAPH_ERROR_UNSUPPORTED_OBJECT,
  GRAPH_ERROR_BUILTIN_IDENTITY,
  GRAPH_ERROR_REFCOUNT_MISMATCH,
  GRAPH_ERROR_WEAK_ONLY_CLOSURE,
  GRAPH_ERROR_DEPTH_EXCEEDED,
  GRAPH_ERROR_RESOURCE_LIMIT,
  GRAPH_ERROR_MALFORMED_GRPH,
  GRAPH_ERROR_INTERNAL
} GraphErrorCode;

const char *GraphErrorCode_toString(GraphErrorCode code);

typedef struct GraphEncoder GraphEncoder;

/* Measurement-only counters for the donor STRG pointer-identity lookup used
 * by string interning. They are diagnostic encoder state, never serialized. */
typedef struct {
  uint64_t lookupCount;
  uint64_t probeCount;
  uint64_t lookupNanos;
} GraphEncoderStrgStats;

GraphEncoder *GraphEncoder_create(struct VMContext *vmContext,
                                  struct DataWin *dataWin);
void GraphEncoder_free(GraphEncoder *encoder);

GraphErrorCode GraphEncoder_errorCode(const GraphEncoder *encoder);
const char *GraphEncoder_error(const GraphEncoder *encoder);
void GraphEncoder_getStrgStats(const GraphEncoder *encoder,
                               GraphEncoderStrgStats *outStats);

// Encodes one root RValue into the snapshot-wide tables and returns its wire
// representation. Object payloads are interned before their contents are
// traversed, so cycles are legal. Repeated calls are the synthetic multi-root
// mechanism used before INST/DSCR/ROOM exist.
bool GraphEncoder_encodeRValue(GraphEncoder *encoder, const RValue *value,
                               VssnapWireRValue *outWire);

// Registers and encodes a live-room Instance object. Live instances are not
// RVALUE_STRUCT values; instance-valued numeric references remain
// INT32/ASSET_TYPE_INSTANCE scalars.
bool GraphEncoder_encodeInstanceRef(GraphEncoder *encoder,
                                    struct Instance *instance,
                                    VssnapGraphRef *outRef);

// Role/ownership annotations supplied by the future INST/ROOM capturers. They
// are inputs to global refcount closure, not trusted payload refcounts:
// structInstances entries contribute +1, staticStructs/staticParent contribute
// +0, and globalScopeInstance contributes +0.
bool GraphEncoder_noteStructRegistryEntry(GraphEncoder *encoder,
                                          struct Instance *structInstance);
bool GraphEncoder_noteStaticStruct(GraphEncoder *encoder, int32_t codeIndex,
                                   struct Instance *structInstance);
bool GraphEncoder_noteGlobalScopeInstance(GraphEncoder *encoder,
                                          struct Instance *instance);

// Validates the complete serialized ownership closure. buildGRPH also performs
// this step.
bool GraphEncoder_finish(GraphEncoder *encoder);

// Builds canonical GRPH chunk bytes. The caller owns *outBytes and releases
// them with free.
bool GraphEncoder_buildGRPH(GraphEncoder *encoder, uint8_t **outBytes,
                            size_t *outLen);

typedef struct GraphDecoder GraphDecoder;

GraphDecoder *GraphDecoder_create(struct VMContext *vmContext,
                                  struct DataWin *dataWin);
void GraphDecoder_free(GraphDecoder *decoder);
void GraphDecoder_releaseObjects(GraphDecoder *decoder);
char **GraphDecoder_takeOwnedMethodNames(GraphDecoder *decoder);

GraphErrorCode GraphDecoder_errorCode(const GraphDecoder *decoder);
const char *GraphDecoder_error(const GraphDecoder *decoder);

// Loads and shell-allocates the complete GRPH chunk, then fills all object
// contents in a second pass. Refcounts are still zero until external
// roots/roles have been decoded and GraphDecoder_finish succeeds.
bool GraphDecoder_loadGRPH(GraphDecoder *decoder, const uint8_t *bytes,
                           size_t len);

// Decodes one external pure-ref RValue (for example a synthetic INST/DSCR/ROOM
// root) and counts its strong ownership edge in the global closure.
bool GraphDecoder_decodeRValue(GraphDecoder *decoder,
                               const VssnapWireRValue *wire, RValue *outValue);

bool GraphDecoder_noteStructRegistryEntry(GraphDecoder *decoder,
                                          uint32_t structGraphId);
bool GraphDecoder_noteStaticStruct(GraphDecoder *decoder, int32_t codeIndex,
                                   uint32_t structGraphId);
// The global scope object has STRUCT_OBJECT_INDEX and therefore lives in the
// structs table; the argument is its struct-table graph id. It contributes zero
// registry/refcount edges.
bool GraphDecoder_noteGlobalScopeInstance(GraphDecoder *decoder,
                                          uint32_t structGraphId);

// Reconstructs refcounts once globally and validates that every non-pinned
// refcounted object has a positive closure. Returns false without partially
// trusting payload refcounts.
bool GraphDecoder_finish(GraphDecoder *decoder);

GMLArray *GraphDecoder_getArray(GraphDecoder *decoder, uint32_t graphId);
GMLMethod *GraphDecoder_getMethod(GraphDecoder *decoder, uint32_t graphId);
struct Instance *GraphDecoder_getStruct(GraphDecoder *decoder,
                                        uint32_t graphId);
struct Instance *GraphDecoder_getInstance(GraphDecoder *decoder,
                                          uint32_t graphId);

// ===[ B1 graph-walker census ]===
// Reachability census over real engine objects, independent of constructor
// provenance. The returned pointer arrays are malloc-owned by the caller and
// released with GraphObjectCensus_free; the pointed-to engine objects remain
// owned by their caller.
typedef struct {
  GMLArray **arrays;
  size_t arrayCount;
  GMLMethod **methods;
  size_t methodCount;
  struct Instance **structs;
  size_t structCount;
  struct Instance **instances;
  size_t instanceCount;
} GraphObjectCensus;

void GraphObjectCensus_free(GraphObjectCensus *census);
bool GraphWalker_censusRValue(const RValue *root, GraphObjectCensus *outCensus);
bool GraphWalker_censusRunner(Runner *runner, GraphObjectCensus *outCensus);

#endif /* _BS_SNAPSHOT_GRAPH_H_ */
