#ifndef _BS_OVERLAY_FILE_SYSTEM_H_
#define _BS_OVERLAY_FILE_SYSTEM_H_

#include "common.h"
#include "file_system.h"
#include "utils.h"

// OverlayFileSystem implements GameMaker's two-area sandboxed file system on top of plain stdio.
// It holds two base paths:
// * bundlePath: read-only "File Bundle" area, where Included Files and the data.win live.
// * savePath: read/write "Save Area", the only place writes are allowed.
//
// Read operations check savePath first and fall back to bundlePath.
// Writes always target savePath. delete only acts on savePath (it will not touch a same-named file in the bundle).
//
// HERMETIC SAVE-AREA READS: when hermeticSaveReads is set (the cli wires it exactly when
// --save-folder is passed explicitly), the bundle fallback is restricted to relative paths
// declared as shipped read-only Included Files through --bundle-include-file. Every other
// relative read resolves inside the save area exclusively: loose mutable-state files
// (save/settings/backup payloads) that a stray write landed in the bundle directory can
// never leak into the game's observed initial state. This closes the P1a oracle-gate
// contamination vector without touching the GameMaker fallback semantics of legacy
// bundle==save runs.
//
// https://manual.gamemaker.io/lts/en/Additional_Information/The_File_System.htm
typedef struct {
    FileSystem base;
    char* bundlePath; // includes trailing '/'
    char* savePath; // includes trailing '/'
    bool hermeticSaveReads;
    // stb_ds string-keyed set of normalized relative paths allowed to fall back to the
    // bundle in hermetic mode. Only consulted when hermeticSaveReads is set; keys are
    // owned by the table.
    StringBooleanEntry* bundleIncludeFiles;
    // stb_ds string-keyed set of relative paths whose bundle copy has already been
    // reported as hidden by hermetic reads (once-per-path warnings).
    StringBooleanEntry* hermeticWarnedPaths;
    // Canonical relative comparison keys for the already-resolved round-trip fast path,
    // computed once at creation. NULL for absolute roots (the fast path can never fire
    // for them: every candidate reaching it is relative) and for roots whose own lexical
    // form escapes upward; the empty string for dot roots, which never matches. This is
    // what lets canonicalized round-trip inputs be recognized without trusting raw
    // lexical prefixes (the R2-F1 relative-root traversal escape).
    char* bundleCanonicalRoot;
    char* saveCanonicalRoot;
} OverlayFileSystem;

OverlayFileSystem* OverlayFileSystem_create(const char* bundlePath, const char* savePath);
// Enables hermetic save-area reads on an existing overlay. includeFiles is a plain C array
// of includeFileCount strings (borrowed, not consumed; may be null when count is zero)
// naming the relative paths that remain readable from the bundle; every other relative
// read resolves inside the save area exclusively. Paths are normalized with the same
// backslash-to-slash rule as game-supplied paths. Pass a zero count for total hermeticity.
// Idempotent. Returns true when hermetic mode was enabled. Returns false WITHOUT
// enabling anything when the save and bundle roots are not physically separable -
// exact overlap or a bundle directory physically contained in the save area - because
// the read-only bundle boundary is meaningless there; the refusal is logged with an
// actionable correction. A save root inside the bundle stays supported (save-first
// precedence shadows it soundly). Callers must treat false as fatal configuration.
bool OverlayFileSystem_configureHermeticSaveReads(OverlayFileSystem* fs, char** includeFiles,
                                                  int includeFileCount);
void OverlayFileSystem_destroy(OverlayFileSystem* fs);

#endif /* _BS_OVERLAY_FILE_SYSTEM_H_ */
