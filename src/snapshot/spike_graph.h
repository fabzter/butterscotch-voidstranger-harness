#ifndef _BS_SPIKE_GRAPH_H_
#define _BS_SPIKE_GRAPH_H_

#include <stddef.h>
#include <stdint.h>

#include "rvalue.h"

// Phase-0 vertical-slice graph codec. This is spike infrastructure, not the
// final VSSNAP1 schema: it proves that cyclic/shared ownership identity can
// round-trip through graph ids before the real serializer is built.
//
// GraphInternTables are encode scratch state. spike_graph_encode resets a
// caller-supplied table before use so repeated encodes remain deterministic;
// passing nullptr uses a temporary table. The tables intern arrays, methods,
// structs, and strings in one graph-id namespace and assign an id before the
// corresponding contents are emitted.
typedef struct GraphInternTables GraphInternTables;

GraphInternTables* spike_graph_intern_tables_create(void);
void spike_graph_intern_tables_destroy(GraphInternTables* tables);
void spike_graph_intern_tables_reset(GraphInternTables* tables);

// Encodes the object graph reachable from root into a newly malloc'd byte
// buffer. Returns nullptr on validation/encode failure. The caller owns the
// returned bytes and releases them with free().
uint8_t* spike_graph_encode(const RValue* root, GraphInternTables* tables, size_t* out_len);

// Decodes a detached graph. The returned RValue pointer is owned by the
// decoder backing object and must be released exactly once with
// spike_graph_free using the same pointer. The backing container also retains
// one strong ref on every decoded array/method/struct; that ref is visible in
// refCount and prevents ordinary engine mutation (for example replacing an
// owned array slot) from freeing object memory before spike_graph_free.
//
// Mutation contract: before spike_graph_free, callers may mutate in place only
// by writing scalar/non-reference values (including overwriting a reference slot
// with a scalar). Do not insert or duplicate reference-valued RValues, detach
// decoded objects for independent ownership, or use decoded objects after
// spike_graph_free; foreign-object lifetime and arbitrary reference-topology
// edits are Phase 1 scope.
//
// Struct lifecycle scope: structs are decoded detached with
// structRegistryIndex=-1. Registry membership and the runner registry's
// implicit refs are Phase 1 scope, not modeled by this spike. Pinned structs
// bypass positive-refcount validation by design because pinned engine structs
// are excluded from refcount-driven collection.
RValue* spike_graph_decode(const uint8_t* bytes, size_t len);

// Frees a graph returned by spike_graph_decode, including cyclic arrays.
// Do not pass a stack RValue or a pointer not returned by spike_graph_decode.
void spike_graph_free(RValue* root);

// Content-sensitive canonical graph digest. Object ids are assigned by the
// canonical traversal rather than taken from memory addresses, unordered
// struct entries are sorted by key, and IEEE real bits are mixed bytewise.
uint64_t spike_graph_digest(const RValue* root);

#endif /* _BS_SPIKE_GRAPH_H_ */
