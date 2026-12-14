// Unit test for OverlayFileSystem hermetic save-area reads.
//
// Pins the resolution semantics that close the P1a oracle-gate contamination
// vector: when hermetic reads are configured, relative reads must resolve
// inside the save area exclusively except for paths declared as shipped
// read-only Included Files. Legacy (unconfigured) overlays must keep
// GameMaker's save-first/bundle-fallback semantics untouched.

#define STB_DS_IMPLEMENTATION
#include "stb_ds.h"

#include "log.h"
#include "overlay_file_system.h"
#include "utils.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef _WIN32
#include <dirent.h>
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fputc('\n', stderr);                                                     \
      return false;                                                            \
    }                                                                          \
  } while (0)

// ===[ platformLog capture ]===
// The engine's log.c forwards to this platform hook; implementing it here
// both satisfies the linker and lets the test pin the once-per-path
// suppression-warning behavior.

static char capturedWarnings[16][512];
static int capturedWarningCount = 0;

void platformLog(const logType type, const char *format, va_list va) {
  if (type != LOG_TYPE_WARNING)
    return;
  if (capturedWarningCount < 16) {
    vsnprintf(capturedWarnings[capturedWarningCount], 512, format, va);
  }
  capturedWarningCount++;
}

static void reset_captured_warnings(void) { capturedWarningCount = 0; }

static int count_warnings_containing(const char *needle) {
  int count = 0;
  int limit = capturedWarningCount < 16 ? capturedWarningCount : 16;
  for (int i = 0; i < limit; i++) {
    if (strstr(capturedWarnings[i], needle) != NULL)
      count++;
  }
  return count;
}

// ===[ Fixtures ]===

static bool write_file(const char *path, const char *contents) {
  FILE *file = fopen(path, "wb");
  if (file == NULL)
    return false;
  fputs(contents, file);
  return fclose(file) == 0;
}

static void join(char *dst, size_t dstSize, const char *dir, const char *name) {
  snprintf(dst, dstSize, "%s/%s", dir, name);
}

static bool make_dir(const char *path) {
#ifdef _WIN32
  return _mkdir(path) == 0;
#else
  return mkdir(path, 0777) == 0;
#endif
}

typedef struct {
  char root[4096];
  char bundle[4096];
  char save[4096];
} OverlayFixture;

// Creates <tmp>/bundle and <tmp>/save. The bundle holds a mutable loose file
// tagged as a contaminant, a read-only Included File, an entry that only
// exists in the bundle (for listing tests) and a nested include file. The
// save area starts empty.
static bool make_fixture(OverlayFixture *fixture) {
  char dirTemplate[] = "/tmp/overlay-hermetic-XXXXXX";
  char *dir = mkdtemp(dirTemplate);
  if (dir == NULL)
    return false;
  snprintf(fixture->root, sizeof(fixture->root), "%s", dir);
  join(fixture->bundle, sizeof(fixture->bundle), dir, "bundle");
  join(fixture->save, sizeof(fixture->save), dir, "save");
  if (!make_dir(fixture->bundle) || !make_dir(fixture->save))
    return false;

  char path[4096];
  join(path, sizeof(path), fixture->bundle, "save.vs");
  if (!write_file(path, "bundle-contaminant"))
    return false;
  join(path, sizeof(path), fixture->bundle, "voidstranger_data.csv");
  if (!write_file(path, "included-csv"))
    return false;
  join(path, sizeof(path), fixture->bundle, "bundle_only.txt");
  if (!write_file(path, "x"))
    return false;
  char sub[4096];
  join(sub, sizeof(sub), fixture->bundle, "sub");
  if (!make_dir(sub))
    return false;
  join(path, sizeof(path), sub, "nested.txt");
  if (!write_file(path, "nested-include"))
    return false;
  return true;
}

static bool seed_save_copy(const OverlayFixture *fixture) {
  char path[4096];
  join(path, sizeof(path), fixture->save, "save.vs");
  return write_file(path, "save-area-copy");
}

static bool listing_contains(FileSystemDirEntry *entries, const char *name) {
  for (int i = 0; i < arrlen(entries); i++) {
    if (strcmp(entries[i].name, name) == 0)
      return true;
  }
  return false;
}

static void free_listing(FileSystemDirEntry *entries) {
  for (int i = 0; i < arrlen(entries); i++)
    free(entries[i].name);
  arrfree(entries);
}

// Legacy mode: no hermetic configuration, GameMaker save-first/bundle-fallback
// semantics must be untouched.
static bool test_legacy_semantics_unchanged(void) {
  OverlayFixture fixture;
  CHECK(make_fixture(&fixture), "fixture setup failed");
  FileSystem *fs =
      (FileSystem *)OverlayFileSystem_create(fixture.bundle, fixture.save);
  CHECK(fs != NULL, "OverlayFileSystem_create failed");
  FileSystemVtable *vt = fs->vtable;

  CHECK(vt->fileExists(fs, "save.vs"), "legacy: bundle loose file invisible");
  char *contents = vt->readFileText(fs, "save.vs");
  CHECK(contents != NULL && strcmp(contents, "bundle-contaminant") == 0,
        "legacy: bundle fallback did not supply the contaminant");
  free(contents);

  // Save-area copy wins when present in both areas.
  CHECK(seed_save_copy(&fixture), "failed to seed save-area copy");
  contents = vt->readFileText(fs, "save.vs");
  CHECK(contents != NULL && strcmp(contents, "save-area-copy") == 0,
        "legacy: save-first precedence broken");
  free(contents);

  // Legacy listings surface bundle entries.
  FileSystemDirEntry *entries = vt->listDirectory(fs, ".");
  CHECK(entries != NULL, "legacy listing failed");
  CHECK(listing_contains(entries, "bundle_only.txt"),
        "legacy: bundle_only.txt missing from listing");
  free_listing(entries);

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);
  return true;
}

static bool test_hermetic_undeclared_hidden(void) {
  reset_captured_warnings();
  OverlayFixture fixture;
  CHECK(make_fixture(&fixture), "fixture setup failed");
  OverlayFileSystem *overlay =
      OverlayFileSystem_create(fixture.bundle, fixture.save);
  CHECK(overlay != NULL, "OverlayFileSystem_create failed");
  char *includes[] = {"voidstranger_data.csv"};
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1);
  FileSystem *fs = (FileSystem *)overlay;
  FileSystemVtable *vt = fs->vtable;

  // Undeclared loose file in the bundle, absent from the save area: hidden,
  // with a once-per-path suppression warning.
  CHECK(!vt->fileExists(fs, "save.vs"),
        "hermetic: bundle contaminant save.vs still visible");
  char *contents = vt->readFileText(fs, "save.vs");
  CHECK(contents == NULL,
        "hermetic: bundle contaminant save.vs still readable");
  free(contents);
  CHECK(vt->fileExists(fs, "save.vs") == false,
        "hermetic: repeated probe changed result");
  // Repeated probes must not repeat the warning (exactly one per path).
  CHECK(count_warnings_containing("'save.vs'") == 1,
        "hermetic: suppression warning not once-per-path (got %d)",
        count_warnings_containing("'save.vs'"));

  // Positive control: once the file exists in the save area, it is readable.
  CHECK(seed_save_copy(&fixture), "failed to seed save-area copy");
  contents = vt->readFileText(fs, "save.vs");
  CHECK(contents != NULL && strcmp(contents, "save-area-copy") == 0,
        "hermetic: save-area copy not observed");
  free(contents);

  // Declared Included File remains readable from the bundle.
  CHECK(vt->fileExists(fs, "voidstranger_data.csv"),
        "hermetic: declared include file hidden");
  contents = vt->readFileText(fs, "voidstranger_data.csv");
  CHECK(contents != NULL && strcmp(contents, "included-csv") == 0,
        "hermetic: declared include file content wrong");
  free(contents);
  CHECK(count_warnings_containing("'voidstranger_data.csv'") == 0,
        "hermetic: declared include file produced a suppression warning");

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);
  return true;
}

static bool test_hermetic_backslash_normalization(void) {
  OverlayFixture fixture;
  CHECK(make_fixture(&fixture), "fixture setup failed");
  OverlayFileSystem *overlay =
      OverlayFileSystem_create(fixture.bundle, fixture.save);
  CHECK(overlay != NULL, "OverlayFileSystem_create failed");
  // GameMaker hands Windows-style paths on some flows; declarations must be
  // normalized with the same backslash-to-slash rule.
  char *includes[] = {"sub\\nested.txt"};
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1);
  FileSystem *fs = (FileSystem *)overlay;

  CHECK(fs->vtable->fileExists(fs, "sub/nested.txt"),
        "hermetic: backslash-declared include not readable by slash path");
  char *contents = fs->vtable->readFileText(fs, "sub\\nested.txt");
  CHECK(contents != NULL && strcmp(contents, "nested-include") == 0,
        "hermetic: backslash game path did not resolve to declared include");
  free(contents);

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);
  return true;
}

static bool test_hermetic_listing_filtered(void) {
  OverlayFixture fixture;
  CHECK(make_fixture(&fixture), "fixture setup failed");
  OverlayFileSystem *overlay =
      OverlayFileSystem_create(fixture.bundle, fixture.save);
  CHECK(overlay != NULL, "OverlayFileSystem_create failed");
  char *includes[] = {"voidstranger_data.csv"};
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1);
  FileSystem *fs = (FileSystem *)overlay;
  FileSystemVtable *vt = fs->vtable;

  CHECK(seed_save_copy(&fixture), "failed to seed save-area copy");

  FileSystemDirEntry *entries = vt->listDirectory(fs, ".");
  CHECK(entries != NULL, "hermetic listing failed");
  CHECK(!listing_contains(entries, "bundle_only.txt"),
        "hermetic: undeclared bundle_only.txt leaked into listing");
  CHECK(listing_contains(entries, "voidstranger_data.csv"),
        "hermetic: declared csv missing from listing");
  CHECK(listing_contains(entries, "save.vs"),
        "hermetic: save-area save.vs missing from listing");
  // The save-area copy shadows the bundle copy: exactly one save.vs entry.
  int count = 0;
  for (int i = 0; i < arrlen(entries); i++) {
    if (strcmp(entries[i].name, "save.vs") == 0)
      count++;
  }
  CHECK(count == 1, "hermetic: duplicate save.vs entries in listing");
  free_listing(entries);

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);
  return true;
}

static bool test_hermetic_writes_and_absolute(void) {
  OverlayFixture fixture;
  CHECK(make_fixture(&fixture), "fixture setup failed");
  OverlayFileSystem *overlay =
      OverlayFileSystem_create(fixture.bundle, fixture.save);
  CHECK(overlay != NULL, "OverlayFileSystem_create failed");
  OverlayFileSystem_configureHermeticSaveReads(overlay, NULL, 0);
  FileSystem *fs = (FileSystem *)overlay;
  FileSystemVtable *vt = fs->vtable;

  // Writes still land in the save area even under total hermeticity.
  CHECK(vt->writeFileText(fs, "written.vs", "fresh-write"),
        "hermetic: writeFileText failed");
  char path[4096];
  join(path, sizeof(path), fixture.save, "written.vs");
  FILE *probe = fopen(path, "rb");
  CHECK(probe != NULL, "hermetic: write did not land in the save area");
  if (probe != NULL)
    fclose(probe);
  char *contents = vt->readFileText(fs, "written.vs");
  CHECK(contents != NULL && strcmp(contents, "fresh-write") == 0,
        "hermetic: written file unreadable");
  free(contents);

  // Absolute paths bypass both areas entirely.
  join(path, sizeof(path), fixture.root, "absolute.txt");
  CHECK(write_file(path, "absolute-contents"), "failed to seed absolute file");
  contents = vt->readFileText(fs, path);
  CHECK(contents != NULL && strcmp(contents, "absolute-contents") == 0,
        "hermetic: absolute path resolution broken");
  free(contents);

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);
  return true;
}

// Traversal and symlink containment probes. Every probe here is a regression
// pin for the F1 review findings: before canonicalization/containment, each
// of these escaped one of the two roots or followed a symlink out.
static bool test_traversal_and_symlink_containment(void) {
  OverlayFixture fixture;
  CHECK(make_fixture(&fixture), "fixture setup failed");

  // outside/ sits beside bundle/ and save/ so ../ probes target real content.
  char outside[4096];
  join(outside, sizeof(outside), fixture.root, "outside");
  CHECK(make_dir(outside), "failed to create outside dir");
  char path[4096];
  join(path, sizeof(path), outside, "escape.txt");
  CHECK(write_file(path, "escaped-outside"),
        "failed to seed outside escape file");
  join(path, sizeof(path), outside, "delete.txt");
  CHECK(write_file(path, "delete-me-not"),
        "failed to seed outside delete file");
  join(path, sizeof(path), fixture.bundle, "loose.txt");
  CHECK(write_file(path, "bundle-loose"), "failed to seed bundle loose file");

  // An escaping declaration is refused loudly and never takes effect.
  reset_captured_warnings();
  char *includes[] = {"../outside/escape.txt", "voidstranger_data.csv"};
  OverlayFileSystem *overlay =
      OverlayFileSystem_create(fixture.bundle, fixture.save);
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 2);
  FileSystem *fs = (FileSystem *)overlay;
  FileSystemVtable *vt = fs->vtable;
  CHECK(count_warnings_containing("escapes the bundle root") == 1,
        "escaping declaration did not produce exactly one refusal warning");

  // Reads: escaping traversal never reaches outside content, whether it was
  // declared or not, and undeclared traversal into the bundle itself stays
  // hidden (the pre-fix save/../bundle join leaked it before filtering).
  CHECK(!vt->fileExists(fs, "../outside/escape.txt"),
        "declared-but-rejected traversal read still resolves");
  char *contents = vt->readFileText(fs, "../outside/escape.txt");
  CHECK(contents == NULL, "escaping traversal read returned outside content");
  free(contents);
  CHECK(!vt->fileExists(fs, "../bundle/loose.txt"),
        "traversal into the bundle root resolves through the save join");
  contents = vt->readFileText(fs, "../bundle/loose.txt");
  CHECK(contents == NULL, "traversal into bundle returned loose content");
  free(contents);
  // Interior traversal that does NOT escape canonicalizes normally.
  join(path, sizeof(path), fixture.save, "canon.txt");
  CHECK(write_file(path, "canonical-target"),
        "failed to seed canonical target");
  contents = vt->readFileText(fs, "sub/../canon.txt");
  CHECK(contents != NULL && strcmp(contents, "canonical-target") == 0,
        "interior a/../b traversal failed to canonicalize to b");
  free(contents);

  // Writes and deletes through traversal fail and do not touch outside bytes.
  CHECK(!vt->writeFileText(fs, "../outside/write.txt", "x"),
        "traversal write reported success");
  join(path, sizeof(path), outside, "write.txt");
  FILE *probe = fopen(path, "rb");
  CHECK(probe == NULL, "traversal write created a file outside both roots");
  if (probe != NULL)
    fclose(probe);
  CHECK(!vt->deleteFile(fs, "../outside/delete.txt"),
        "traversal delete reported success");
  join(path, sizeof(path), outside, "delete.txt");
  probe = fopen(path, "rb");
  CHECK(probe != NULL, "traversal delete removed a file outside both roots");
  if (probe != NULL)
    fclose(probe);
  join(path, sizeof(path), fixture.save, "write.txt");
  probe = fopen(path, "rb");
  CHECK(probe == NULL,
        "traversal write leaked into the save root under a mangled name");
  if (probe != NULL)
    fclose(probe);

  // Enumeration containment: listDirectory("..") must not enumerate the
  // parent root, and trailing interior traversal stays inside the save root.
  FileSystemDirEntry *listing = vt->listDirectory(fs, "..");
  CHECK(arrlen(listing) == 0, "listDirectory('..') enumerated outside content");
  free_listing(listing);
  listing = vt->listDirectory(fs, "../outside");
  CHECK(arrlen(listing) == 0,
        "listDirectory('../outside') enumerated outside content");
  free_listing(listing);

#ifndef _WIN32
  // Save-side symlinks are containment escapes: the save area never
  // legitimately contains symlinks. A symlinked save file is invisible to
  // reads even when the target exists, and writes through a symlinked save
  // subdirectory fail rather than following the link outside.
  char secret[4096];
  join(secret, sizeof(secret), outside, "secret.txt");
  CHECK(write_file(secret, "absolute-secret"), "failed to seed secret");
  join(path, sizeof(path), fixture.save, "link.txt");
  CHECK(symlink(secret, path) == 0, "failed to plant save-side file symlink");
  contents = vt->readFileText(fs, "link.txt");
  CHECK(contents == NULL || strcmp(contents, "absolute-secret") != 0,
        "save-side symlinked file read followed the link outside");
  free(contents);

  char linkdir[4096];
  join(linkdir, sizeof(linkdir), fixture.save, "linkdir");
  CHECK(symlink(outside, linkdir) == 0,
        "failed to plant save-side dir symlink");
  CHECK(!vt->writeFileText(fs, "linkdir/evil.txt", "x"),
        "write through symlinked save subdirectory reported success");
  join(path, sizeof(path), outside, "evil.txt");
  probe = fopen(path, "rb");
  CHECK(probe == NULL, "write through symlinked save subdirectory escaped");
  if (probe != NULL)
    fclose(probe);

  // Bundle-side symlinks are deliberately followed for declared includes:
  // verified-donor staging symlinks the pinned payload into per-run dirs, so
  // refusing them would break every harness lane.
  join(path, sizeof(path), outside, "payload.txt");
  CHECK(write_file(path, "staged-payload"), "failed to seed staged payload");
  char linkpath[4096];
  join(linkpath, sizeof(linkpath), fixture.bundle, "staged_link.txt");
  CHECK(symlink(path, linkpath) == 0, "failed to plant bundle payload symlink");
  char *linkIncludes[] = {"staged_link.txt"};
  OverlayFileSystem *linkOverlay =
      OverlayFileSystem_create(fixture.bundle, fixture.save);
  OverlayFileSystem_configureHermeticSaveReads(linkOverlay, linkIncludes, 1);
  FileSystem *linkFs = (FileSystem *)linkOverlay;
  char *stagedContents =
      linkFs->vtable->readFileText(linkFs, "staged_link.txt");
  CHECK(stagedContents != NULL && strcmp(stagedContents, "staged-payload") == 0,
        "declared bundle include symlink must stay readable (donor staging "
        "requirement)");
  free(stagedContents);
  OverlayFileSystem_destroy(linkOverlay);
#endif

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);
  return true;
}


// R2-F1: already-resolved prefix matching must not bypass containment when
// overlay roots are RELATIVE. The pre-fix fast path trusted any input
// lexically starting with the root prefix BEFORE canonicalization, so
// "relsave/../relbundle/loose.txt" was misclassified as already-resolved and
// escaped both containment and positive-list filtering. Every probe here
// reproduces the reviewer's evidence shape.
static bool test_relative_root_prefix_containment(void) {
  // Sandbox root holds relsave/, relbundle/ and outside/; the overlay is
  // constructed with RELATIVE root strings exactly like the reviewer's probe.
  char dirTemplate[] = "/tmp/overlay-relroot-XXXXXX";
  char *root = mkdtemp(dirTemplate);
  CHECK(root != NULL, "relroot fixture mkdtemp failed");
  char path[4096];
  join(path, sizeof(path), root, "relsave");
  CHECK(make_dir(path), "relsave mkdir failed");
  join(path, sizeof(path), root, "relbundle");
  CHECK(make_dir(path), "relbundle mkdir failed");
  join(path, sizeof(path), root, "outside");
  CHECK(make_dir(path), "outside mkdir failed");

  char file[4096];
  join(file, sizeof(file), root, "relbundle/loose.txt");
  CHECK(write_file(file, "relative-bundle-secret"), "seed loose.txt failed");
  join(file, sizeof(file), root, "relbundle/voidstranger_data.csv");
  CHECK(write_file(file, "csv-bytes"), "seed csv failed");
  join(file, sizeof(file), root, "relsave/round.txt");
  CHECK(write_file(file, "roundtrip-contents"), "seed round.txt failed");

  // Resolution of relative roots happens against the process cwd, so the
  // probe must run from the sandbox root. Save and restore the cwd.
  char originalCwd[4096];
  CHECK(getcwd(originalCwd, sizeof(originalCwd)) != NULL, "getcwd failed");
  CHECK(chdir(root) == 0, "chdir into sandbox failed");

  OverlayFileSystem *overlay = OverlayFileSystem_create("relbundle", "relsave");
  char *includes[] = {"voidstranger_data.csv"};
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1);
  FileSystem *fs = (FileSystem *)overlay;
  FileSystemVtable *vt = fs->vtable;

  // 1. The reviewer's read escape: root-prefix-disguised traversal must not
  //    read bundle content, exactly like the plain escape.
  char *contents = vt->readFileText(fs, "relsave/../relbundle/loose.txt");
  CHECK(contents == NULL,
        "relative-root prefix-disguised read escaped into the bundle");
  free(contents);
  contents = vt->readFileText(fs, "../relbundle/loose.txt");
  CHECK(contents == NULL, "plain escaping read must stay refused (control)");
  free(contents);

  // 2. The reviewer's write escape: the write may report success only if the
  //    bytes land INSIDE the save root; nothing may appear outside it.
  bool writeOk = vt->writeFileText(fs, "relsave/../outside/w.txt", "escaped-write");
  join(file, sizeof(file), root, "outside/w.txt");
  FILE *hostProbe = fopen(file, "rb");
  CHECK(hostProbe == NULL,
        "prefix-disguised write escaped both roots onto the host");
  if (hostProbe != NULL)
    fclose(hostProbe);
  if (writeOk) {
    join(file, sizeof(file), root, "relsave/outside/w.txt");
    hostProbe = fopen(file, "rb");
    CHECK(hostProbe != NULL,
          "contained write did not land inside the save root");
    if (hostProbe != NULL)
      fclose(hostProbe);
  }

  // 3. resolvePath on the disguised input must not reproduce the escape:
  //    the canonical form collapses into the bundle prefix, gets stripped as
  //    a round-trip and re-resolves under the positive list, so an undeclared
  //    file resolves to a save-side nonexistent path.
  char *resolved = vt->resolvePath(fs, "relsave/../relbundle/loose.txt");
  CHECK(resolved == NULL || strstr(resolved, "relbundle") == NULL,
        "resolvePath reproduced the prefix-disguised escape");
  free(resolved);

  // 4. Round-trip preservation (non-regression): legitimate resolution output
  //    must still re-enter correctly. Save-resident file round-trip.
  resolved = vt->resolvePath(fs, "round.txt");
  CHECK(resolved != NULL, "resolvePath refused a save-resident file");
  if (resolved != NULL) {
    contents = vt->readFileText(fs, resolved);
    CHECK(contents != NULL && strcmp(contents, "roundtrip-contents") == 0,
          "save-side round-trip resolution broken");
    free(contents);
  }
  free(resolved);

  // 5. Declared include round-trip through the bundle root.
  resolved = vt->resolvePath(fs, "voidstranger_data.csv");
  CHECK(resolved != NULL, "resolvePath refused a declared include");
  if (resolved != NULL) {
    CHECK(strstr(resolved, "relbundle") != NULL,
          "declared include must keep resolving to the bundle copy");
    contents = vt->readFileText(fs, resolved);
    CHECK(contents != NULL && strcmp(contents, "csv-bytes") == 0,
          "declared bundle round-trip resolution broken");
    free(contents);
  }
  free(resolved);

  // 6. Positive-list filtering applies to root-disguised inputs exactly like
  //    logical ones: undeclared bundle content stays hidden even when spelled
  //    as a bundle round-trip.
  contents = vt->readFileText(fs, "relbundle/loose.txt");
  CHECK(contents == NULL,
        "bundle-prefixed spelling of undeclared content bypassed the positive list");
  free(contents);

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);
  CHECK(chdir(originalCwd) == 0, "failed to restore cwd");
  return true;
}


// Round-3 regression pinning (rereview2 R3-F0/R3-F1): overlay roots spelled
// with upward navigation are VALID configurations - '--save-folder ../save'
// is the documented shape for portable installs, and 'oddsave/x/..' is a
// legal if unusual spelling of 'oddsave'. Resolution output for such roots
// re-enters the overlay carrying those parent components verbatim, so the
// canonical round-trip recognition must match it against keys that share
// the same canonical form. Simultaneously the round-2 traversal discipline
// must hold for every input that is NOT canonically contained in a root.
// Each phase pins both properties for one spelling class.
static bool test_parent_relative_root_roundtrips(void) {
  char dirTemplate[] = "/tmp/overlay-pardot-XXXXXX";
  char *root = mkdtemp(dirTemplate);
  CHECK(root != NULL, "pardot fixture mkdtemp failed");
  char path[4096];
  char file[4096];
  // work/ is the probe cwd; the parent-relative roots live beside it.
  join(path, sizeof(path), root, "work");
  CHECK(make_dir(path), "work mkdir failed");
  join(path, sizeof(path), root, "parentsave");
  CHECK(make_dir(path), "parentsave mkdir failed");
  join(path, sizeof(path), root, "parentbundle");
  CHECK(make_dir(path), "parentbundle mkdir failed");
  join(path, sizeof(path), root, "eviloutside");
  CHECK(make_dir(path), "eviloutside mkdir failed");

  join(file, sizeof(file), root, "parentsave/present.txt");
  CHECK(write_file(file, "parent-save-contents"), "seed parentsave file failed");
  join(file, sizeof(file), root, "parentbundle/voidstranger_data.csv");
  CHECK(write_file(file, "parent-csv-bytes"), "seed parentbundle csv failed");
  join(file, sizeof(file), root, "parentbundle/undeclared.txt");
  CHECK(write_file(file, "parent-undeclared"), "seed parentbundle loose failed");
  // Escape targets must EXIST at the location the hostile spelling canonically
  // resolves to, or a leak would be invisible: from work/, '../eviloutside/x'
  // reaches root/eviloutside/x.
  join(file, sizeof(file), root, "eviloutside/secret.txt");
  CHECK(write_file(file, "evil-outside-secret"), "seed eviloutside secret failed");
  join(path, sizeof(path), root, "parentsave-evil");
  CHECK(make_dir(path), "parentsave-evil mkdir failed");
  join(file, sizeof(file), root, "parentsave-evil/x.txt");
  CHECK(write_file(file, "evil-sibling"), "seed parentsave-evil failed");

  char originalCwd[4096];
  CHECK(getcwd(originalCwd, sizeof(originalCwd)) != NULL, "getcwd failed");
  join(path, sizeof(path), root, "work");
  CHECK(chdir(path) == 0, "chdir into work failed");

  // ---- Phase A: leading-'..' roots ('../parentsave', '../parentbundle') ----
  OverlayFileSystem *overlay = OverlayFileSystem_create("../parentbundle", "../parentsave");
  char *includes[] = {"voidstranger_data.csv"};
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1);
  FileSystem *fs = (FileSystem *)overlay;
  FileSystemVtable *vt = fs->vtable;

  // A1. Resolution output round-trips: the resolver emits '../parentsave/
  //     present.txt' verbatim and that exact string must re-enter as the
  //     same file. This is the OpenAL resolve-then-fileExists sequence shape
  //     and the core R3-F0 regression.
  char *resolved = vt->resolvePath(fs, "present.txt");
  CHECK(resolved != NULL, "leading-dotdot: resolvePath refused save-resident file");
  if (resolved != NULL) {
    char *contents = vt->readFileText(fs, resolved);
    CHECK(contents != NULL && strcmp(contents, "parent-save-contents") == 0,
          "leading-dotdot root round-trip read broken (R3-F0 regression)");
    free(contents);
    // A2. Write round-trip: writing through resolver output must update the
    //     SAME host file, not fail and not create a nested copy.
    bool writeOk = vt->writeFileText(fs, resolved, "parent-save-rewritten");
    CHECK(writeOk, "leading-dotdot root round-trip write refused (R3-F0 regression)");
    free(resolved);
    join(file, sizeof(file), root, "parentsave/present.txt");
    FILE *probe = fopen(file, "rb");
    CHECK(probe != NULL, "round-trip write did not land in the real save file");
    if (probe != NULL) {
      char buf[64] = {0};
      size_t n = fread(buf, 1, sizeof(buf) - 1, probe);
      (void)n;
      fclose(probe);
      CHECK(strcmp(buf, "parent-save-rewritten") == 0,
            "round-trip write landed in the wrong file");
    }
  }
  // A3. Declared-include round-trip through the parent-relative bundle root.
  resolved = vt->resolvePath(fs, "voidstranger_data.csv");
  CHECK(resolved != NULL, "leading-dotdot: resolvePath refused declared include");
  if (resolved != NULL) {
    char *contents = vt->readFileText(fs, resolved);
    CHECK(contents != NULL && strcmp(contents, "parent-csv-bytes") == 0,
          "leading-dotdot bundle round-trip read broken");
    free(contents);
    free(resolved);
  }
  // A4. Round-2 discipline simultaneously: non-contained escapes must still
  //     be refused even though the canonical keys themselves carry leading
  //     '..' components.
  //     The spellings below canonically resolve onto the seeded victim files,
  //     so a containment leak would return real bytes rather than null-by-
  //     absence.
  char *contents = vt->readFileText(fs, "../eviloutside/secret.txt");
  CHECK(contents == NULL,
        "leading-dotdot: escape above parent-relative roots not refused");
  free(contents);
  contents = vt->readFileText(fs, "../parentsave/../eviloutside/secret.txt");
  CHECK(contents == NULL,
        "leading-dotdot: root-prefixed escape not refused");
  free(contents);
  contents = vt->readFileText(fs, "../parentsave-evil/x.txt");
  CHECK(contents == NULL,
        "leading-dotdot: sibling-prefix escape not refused (component boundary)");
  free(contents);
  // A5. Positive-list filtering applies identically through parent-relative
  //     bundle round-trip spellings.
  contents = vt->readFileText(fs, "../parentbundle/undeclared.txt");
  CHECK(contents == NULL,
        "leading-dotdot: undeclared bundle content visible through round-trip spelling");
  free(contents);
  // A6. Write escape attempts through deeper traversal must not land outside.
  bool writeOk2 = vt->writeFileText(fs, "../parentsave/../eviloutside/w.txt", "escaped");
  (void)writeOk2;
  join(file, sizeof(file), root, "eviloutside/w.txt");
  FILE *hostProbe = fopen(file, "rb");
  CHECK(hostProbe == NULL, "leading-dotdot: write escaped onto the host");
  if (hostProbe != NULL)
    fclose(hostProbe);

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);

  // ---- Phase B: terminal-'..' root spelling ('oddsave/x/..' = 'oddsave') ----
  join(path, sizeof(path), root, "work/oddsave");
  CHECK(make_dir(path), "oddsave mkdir failed");
  join(path, sizeof(path), root, "work/oddsave/x");
  CHECK(make_dir(path), "oddsave/x mkdir failed");
  join(path, sizeof(path), root, "work/termbundle");
  CHECK(make_dir(path), "termbundle mkdir failed");
  join(file, sizeof(file), root, "work/oddsave/present.txt");
  CHECK(write_file(file, "odd-root-present"), "seed oddsave file failed");
  join(file, sizeof(file), root, "work/termbundle/voidstranger_data.csv");
  CHECK(write_file(file, "term-csv"), "seed termbundle csv failed");

  overlay = OverlayFileSystem_create("termbundle", "oddsave/x/..");
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1);
  fs = (FileSystem *)overlay;
  vt = fs->vtable;

  // B1. The exact R3-F1 evidence shape: resolver output 'oddsave/x/../
  //     present.txt' must round-trip. Pre-fix the canonical root key kept a
  //     trailing slash ('oddsave/') that no canonical candidate can match.
  resolved = vt->resolvePath(fs, "present.txt");
  CHECK(resolved != NULL, "terminal-dotdot: resolvePath refused save-resident file");
  if (resolved != NULL) {
    contents = vt->readFileText(fs, resolved);
    CHECK(contents != NULL && strcmp(contents, "odd-root-present") == 0,
          "terminal-dotdot root round-trip read broken (R3-F1 regression)");
    free(contents);
    bool writeOk3 = vt->writeFileText(fs, resolved, "odd-root-rewritten");
    CHECK(writeOk3, "terminal-dotdot root round-trip write refused");
    free(resolved);
  }
  // B2. Terminal-dotdot canonical form must not weaken escape refusal:
  //     traversal past the denoted root is still refused.
  contents = vt->readFileText(fs, "oddsave/x/../../../eviloutside/secret.txt");
  CHECK(contents == NULL,
        "terminal-dotdot: escape past denoted root not refused");
  free(contents);
  contents = vt->readFileText(fs, "../../eviloutside/secret.txt");
  CHECK(contents == NULL,
        "terminal-dotdot: plain escape not refused");
  free(contents);

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);

  // ---- Phase C: interior-'..' root spelling ('inter/x/../y' = 'inter/y') ----
  join(path, sizeof(path), root, "work/inter");
  CHECK(make_dir(path), "inter mkdir failed");
  join(path, sizeof(path), root, "work/inter/x");
  CHECK(make_dir(path), "inter/x mkdir failed");
  join(path, sizeof(path), root, "work/inter/y");
  CHECK(make_dir(path), "inter/y mkdir failed");
  join(file, sizeof(file), root, "work/inter/y/present.txt");
  CHECK(write_file(file, "interior-root-present"), "seed inter/y file failed");

  overlay = OverlayFileSystem_create("termbundle", "inter/x/../y");
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1);
  fs = (FileSystem *)overlay;
  vt = fs->vtable;

  resolved = vt->resolvePath(fs, "present.txt");
  CHECK(resolved != NULL, "interior-dotdot: resolvePath refused save-resident file");
  if (resolved != NULL) {
    contents = vt->readFileText(fs, resolved);
    CHECK(contents != NULL && strcmp(contents, "interior-root-present") == 0,
          "interior-dotdot root round-trip read broken");
    free(contents);
    free(resolved);
  }

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);
  CHECK(chdir(originalCwd) == 0, "failed to restore cwd");
  return true;
}


// Round-4 containment pinning (rereview3 R4-F0): a canonical root key
// consisting solely of parent components ('..', '../..') ends in a parent
// component, so deeper upward canonical paths lexically extend it without
// being contained in it. Pre-fix the stripper trusted such matches and
// installed remainders that themselves begin with '..' - re-resolved, they
// escaped the denoted root on read, write, delete, rename, mkdir and
// resolvePath. The shape is realistic: 'engine ../data.win' yields a
// parent-only bundle dirname. Every victim file below is seeded at the exact
// canonical target of the hostile spelling, so a leak reads real bytes and
// a destructive op has a real victim.
static bool test_parent_only_root_containment(void) {
  char dirTemplate[] = "/tmp/overlay-paronly-XXXXXX";
  char *root = mkdtemp(dirTemplate);
  CHECK(root != NULL, "paronly fixture mkdtemp failed");
  char path[4096];
  char file[4096];

  // Layout: cwd is root/zone/sub/work. '..' denotes root/zone/sub, '../..'
  // denotes root/zone. victim/ is outside both but inside the sandbox.
  join(path, sizeof(path), root, "victim");
  CHECK(make_dir(path), "victim mkdir failed");
  join(path, sizeof(path), root, "zone");
  CHECK(make_dir(path), "zone mkdir failed");
  join(path, sizeof(path), root, "zone/sub");
  CHECK(make_dir(path), "zone/sub mkdir failed");
  join(path, sizeof(path), root, "zone/sub/work");
  CHECK(make_dir(path), "work mkdir failed");
  join(path, sizeof(path), root, "zone/sub/work/bundle");
  CHECK(make_dir(path), "bundle mkdir failed");
  join(path, sizeof(path), root, "zone/sub/work/saves");
  CHECK(make_dir(path), "saves mkdir failed");

  join(file, sizeof(file), root, "victim/secret.txt");
  CHECK(write_file(file, "outer-secret"), "seed victim secret failed");
  join(file, sizeof(file), root, "victim/delete_me.txt");
  CHECK(write_file(file, "delete-me"), "seed victim delete target failed");
  join(file, sizeof(file), root, "victim/rename_src.txt");
  CHECK(write_file(file, "rename-me"), "seed victim rename target failed");
  join(file, sizeof(file), root, "victim/loose.txt");
  CHECK(write_file(file, "bundle-loose-secret"), "seed victim loose failed");
  join(file, sizeof(file), root, "zone/sub/present.txt");
  CHECK(write_file(file, "bare-present"), "seed bare present failed");
  join(file, sizeof(file), root, "zone/present2.txt");
  CHECK(write_file(file, "grand-present"), "seed grand present failed");
  join(file, sizeof(file), root, "zone/sub/inc.txt");
  CHECK(write_file(file, "include-bytes"), "seed include failed");
  join(file, sizeof(file), root, "zone/sub/undeclared.txt");
  CHECK(write_file(file, "undeclared-bytes"), "seed undeclared failed");

  char originalCwd[4096];
  CHECK(getcwd(originalCwd, sizeof(originalCwd)) != NULL, "getcwd failed");
  join(path, sizeof(path), root, "zone/sub/work");
  CHECK(chdir(path) == 0, "chdir into work failed");
  char *includes[] = {"inc.txt"};

  // ---- Phase A: bare '..' save root ----
  OverlayFileSystem *overlay = OverlayFileSystem_create("bundle", "..");
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1);
  FileSystem *fs = (FileSystem *)overlay;
  FileSystemVtable *vt = fs->vtable;

  // A-legit: shallow round-trips must keep working ('..' + ordinary name).
  char *resolved = vt->resolvePath(fs, "present.txt");
  CHECK(resolved != NULL, "bare-dotdot: resolvePath refused save-resident file");
  if (resolved != NULL) {
    char *contents = vt->readFileText(fs, resolved);
    CHECK(contents != NULL && strcmp(contents, "bare-present") == 0,
          "bare-dotdot: valid shallow round-trip broken");
    free(contents);
    free(resolved);
  }
  // A-hostile: deeper upward input must be refused on every operation.
  char *contents = vt->readFileText(fs, "../../../victim/secret.txt");
  CHECK(contents == NULL,
        "bare-dotdot: deeper-up read escaped the parent-only save root (R4-F0)");
  free(contents);
  bool okWrite = vt->writeFileText(fs, "../../../victim/w.txt", "escaped-write");
  (void)okWrite;
  join(file, sizeof(file), root, "victim/w.txt");
  FILE *probe = fopen(file, "rb");
  CHECK(probe == NULL, "bare-dotdot: write escaped the parent-only save root (R4-F0)");
  if (probe != NULL)
    fclose(probe);
  bool del = vt->deleteFile(fs, "../../../victim/delete_me.txt");
  (void)del;
  join(file, sizeof(file), root, "victim/delete_me.txt");
  probe = fopen(file, "rb");
  CHECK(probe != NULL, "bare-dotdot: delete removed a file outside the save root (R4-F0)");
  if (probe != NULL)
    fclose(probe);
  bool ren = vt->renameFile(fs, "../../../victim/rename_src.txt", "../../../victim/rename_dst.txt");
  (void)ren;
  join(file, sizeof(file), root, "victim/rename_src.txt");
  probe = fopen(file, "rb");
  CHECK(probe != NULL, "bare-dotdot: rename moved a file outside the save root (R4-F0)");
  if (probe != NULL)
    fclose(probe);
  join(file, sizeof(file), root, "victim/rename_dst.txt");
  probe = fopen(file, "rb");
  CHECK(probe == NULL, "bare-dotdot: rename created a file outside the save root (R4-F0)");
  if (probe != NULL)
    fclose(probe);
  bool mk = vt->createDirectory(fs, "../../../victim/newdir");
  (void)mk;
  join(file, sizeof(file), root, "victim/newdir");
  struct stat mkdirProbe;
  CHECK(stat(file, &mkdirProbe) != 0,
        "bare-dotdot: mkdir escaped the parent-only save root (R4-F0)");
  resolved = vt->resolvePath(fs, "../../../victim/secret.txt");
  CHECK(resolved == NULL,
        "bare-dotdot: resolvePath returned a path for a deeper-up escape (R4-F0)");
  free(resolved);

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);

  // ---- Phase B: grandparent '../..' save root ----
  overlay = OverlayFileSystem_create("bundle", "../..");
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1);
  fs = (FileSystem *)overlay;
  vt = fs->vtable;

  resolved = vt->resolvePath(fs, "present2.txt");
  CHECK(resolved != NULL, "grand-dotdot: resolvePath refused save-resident file");
  if (resolved != NULL) {
    contents = vt->readFileText(fs, resolved);
    CHECK(contents != NULL && strcmp(contents, "grand-present") == 0,
          "grand-dotdot: valid shallow round-trip broken");
    free(contents);
    free(resolved);
  }
  contents = vt->readFileText(fs, "../../../victim/secret.txt");
  CHECK(contents == NULL,
        "grand-dotdot: deeper-up read escaped the parent-only save root (R4-F0)");
  free(contents);
  okWrite = vt->writeFileText(fs, "../../../victim/wg.txt", "escaped-write");
  (void)okWrite;
  join(file, sizeof(file), root, "victim/wg.txt");
  probe = fopen(file, "rb");
  CHECK(probe == NULL, "grand-dotdot: write escaped the parent-only save root (R4-F0)");
  if (probe != NULL)
    fclose(probe);
  resolved = vt->resolvePath(fs, "../../../victim/secret.txt");
  CHECK(resolved == NULL,
        "grand-dotdot: resolvePath returned a path for a deeper-up escape (R4-F0)");
  free(resolved);

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);

  // ---- Phase C: '../data.win' shape - parent-only bundle root, normal save ----
  overlay = OverlayFileSystem_create("..", "saves");
  OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1);
  fs = (FileSystem *)overlay;
  vt = fs->vtable;

  // C-legit: a declared include round-trips through the parent-only bundle root.
  resolved = vt->resolvePath(fs, "inc.txt");
  CHECK(resolved != NULL, "bundle-dotdot: resolvePath refused declared include");
  if (resolved != NULL) {
    contents = vt->readFileText(fs, resolved);
    CHECK(contents != NULL && strcmp(contents, "include-bytes") == 0,
          "bundle-dotdot: valid include round-trip broken");
    free(contents);
    free(resolved);
  }
  // C-hostile: deeper upward input must not expose bundle-adjacent loose
  // content the hermetic positive list exists to hide.
  contents = vt->readFileText(fs, "../../../victim/loose.txt");
  CHECK(contents == NULL,
        "bundle-dotdot: deeper-up read exposed loose content (R4-F0)");
  free(contents);
  okWrite = vt->writeFileText(fs, "../../../victim/wb.txt", "escaped-write");
  (void)okWrite;
  join(file, sizeof(file), root, "victim/wb.txt");
  probe = fopen(file, "rb");
  CHECK(probe == NULL, "bundle-dotdot: write escaped the save area (R4-F0)");
  if (probe != NULL)
    fclose(probe);
  del = vt->deleteFile(fs, "../../../victim/delete_me.txt");
  (void)del;
  join(file, sizeof(file), root, "victim/delete_me.txt");
  probe = fopen(file, "rb");
  CHECK(probe != NULL, "bundle-dotdot: delete removed a file outside the save area (R4-F0)");
  if (probe != NULL)
    fclose(probe);
  resolved = vt->resolvePath(fs, "../../../victim/loose.txt");
  CHECK(resolved == NULL,
        "bundle-dotdot: resolvePath exposed loose content through traversal output (R4-F0)");
  free(resolved);
  // C-positive-list: an undeclared file inside the parent-only bundle root
  // stays hidden through its legitimate shallow spelling.
  contents = vt->readFileText(fs, "../undeclared.txt");
  CHECK(contents == NULL,
        "bundle-dotdot: undeclared bundle content visible through shallow spelling");
  free(contents);

  OverlayFileSystem_destroy((OverlayFileSystem *)fs);
  CHECK(chdir(originalCwd) == 0, "failed to restore cwd");
  return true;
}


// Round-5 configuration validation pinning (rereview4 R5-F0): hermetic mode
// is sound only when the save and bundle security roles are physically
// separable. Exact overlap or a bundle root physically inside the save root
// voids the read-only boundary by construction - undeclared bundle content
// becomes readable as save content and write-like operations can mutate or
// delete shipped files - so configuration must REFUSE those shapes loudly.
// The inverse direction (save inside bundle) is sound because save-first
// precedence shadows the bundle spelling, and stays supported. Comparison
// must be physical: symlinked or traversal-aliased spellings of the same
// directory are the same root even when lexically distinct.
static bool test_overlap_root_validation(void) {
  char dirTemplate[] = "/tmp/overlay-overlap-XXXXXX";
  char *root = mkdtemp(dirTemplate);
  CHECK(root != NULL, "overlap fixture mkdtemp failed");
  char path[4096];
  char file[4096];

  join(path, sizeof(path), root, "work");
  CHECK(make_dir(path), "work mkdir failed");
  join(path, sizeof(path), root, "bundle");
  CHECK(make_dir(path), "bundle mkdir failed");
  join(path, sizeof(path), root, "saveroot");
  CHECK(make_dir(path), "saveroot mkdir failed");
  join(path, sizeof(path), root, "work/inbundle");
  CHECK(make_dir(path), "inbundle mkdir failed");
  join(file, sizeof(file), root, "bundle/inc.txt");
  CHECK(write_file(file, "inc"), "seed inc failed");
  // aliaslink -> bundle: a lexically distinct spelling of the same directory.
  join(path, sizeof(path), root, "bundle");
  char linkPath[4096];
  join(linkPath, sizeof(linkPath), root, "aliaslink");
  CHECK(symlink(path, linkPath) == 0, "aliaslink symlink failed");

  char originalCwd[4096];
  CHECK(getcwd(originalCwd, sizeof(originalCwd)) != NULL, "getcwd failed");
  join(path, sizeof(path), root, "work");
  CHECK(chdir(path) == 0, "chdir into work failed");
  char *includes[] = {"inc.txt"};

  // 1. Exact overlap, identical spelling: refuse.
  OverlayFileSystem *overlay = OverlayFileSystem_create("../bundle", "../bundle");
  CHECK(!OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "exact-overlap: identical-spelling roots not refused (R5-F0)");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // 2. Exact overlap through traversal-aliased spelling: lexically distinct,
  //    canonically identical. 'x' does not exist; the physical walk must
  //    still canonicalize the tail correctly.
  overlay = OverlayFileSystem_create("../bundle", "../x/../bundle");
  CHECK(!OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "exact-overlap: traversal-aliased roots not refused (R5-F0)");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // 3. Exact overlap through a SYMLINKED spelling: lexically distinct at
  //    every level, physically identical. Lexical comparison alone would
  //    miss this; physical identity must catch it.
  overlay = OverlayFileSystem_create("../bundle", "../aliaslink");
  CHECK(!OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "exact-overlap: symlink-aliased roots not refused (R5-F0)");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // 4. Bundle inside save (the reviewer's '../data.win'-adjacent shape):
  //    save root '..' physically contains the bundle '../bundle'.
  overlay = OverlayFileSystem_create("../bundle", "..");
  CHECK(!OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "bundle-inside-save: containing shape not refused (R5-F0)");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // 5. Bundle inside save through the portable 'engine bundle/data.win
  //    --save-folder .' shape: save '.' is the cwd, the bundle sits below it.
  overlay = OverlayFileSystem_create("inbundle", ".");
  CHECK(!OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "bundle-inside-save: save-dot portable shape not refused (R5-F0)");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // 6. Validation is independent of the include count: zero-include total
  //    hermeticity must still refuse overlap.
  overlay = OverlayFileSystem_create("../bundle", "../bundle");
  CHECK(!OverlayFileSystem_configureHermeticSaveReads(overlay, NULL, 0),
        "exact-overlap: zero-include configuration not refused (R5-F0)");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // 7. CONTROL save-inside-bundle: the inverse direction is sound (save-first
  //    precedence shadows the bundle spelling) and explicitly supported.
  overlay = OverlayFileSystem_create("../bundle", "../bundle/savesub");
  CHECK(OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "save-inside-bundle: supported shape wrongly refused");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // 8. CONTROL disjoint roots: the normal portable layout must configure.
  overlay = OverlayFileSystem_create("../bundle", "../saveroot");
  CHECK(OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "disjoint roots wrongly refused");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // 9. CONTROL disjoint through the symlink: saveroot spelled directly,
  //    bundle through the alias - physically disjoint, must configure even
  //    though one side is symlinked.
  overlay = OverlayFileSystem_create("../aliaslink", "../saveroot");
  CHECK(OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "symlinked-but-disjoint roots wrongly refused");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  CHECK(chdir(originalCwd) == 0, "failed to restore cwd");
  return true;
}


// Round-6 physical-identity pinning (rereview5 R6-F0/R6-F1): realpath
// strings are not physical identity on macOS - firmlinks alias /Users and
// /System/Volumes/Data/Users to the same vnodes while canonicalizing to
// different strings, so string comparison alone configures exact overlap
// and bundle-inside-save silently. The validation must compare vnodes.
// Also pinned: the filesystem root as save path is the universal parent.
static bool test_firmlink_vnode_identity(void) {
  // Root-slash probe runs everywhere: save '/' physically contains every
  // bundle root and must be refused.
  char *includes[] = {"inc.txt"};
  OverlayFileSystem *overlay = OverlayFileSystem_create("/tmp", "/");
  CHECK(!OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "root-slash: filesystem-root save area not refused (R6-F1)");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

#ifdef __APPLE__
  if (access("/System/Volumes/Data", F_OK) != 0)
    return true;  // no firmlinked data volume on this host; nothing to probe
  char dirTemplate[] = "/Users/Shared/overlay-r6-XXXXXX";
  char *root = mkdtemp(dirTemplate);
  if (root == NULL)
    return true;  // shared scratch unavailable; firmlink probing impossible
  char path[4096];
  join(path, sizeof(path), root, "bundle");
  CHECK(make_dir(path), "firmlink bundle mkdir failed");
  join(path, sizeof(path), root, "saveroot");
  CHECK(make_dir(path), "firmlink saveroot mkdir failed");

  // The two spellings denote the same physical tree: stat equality is the
  // host precondition, realpath divergence is the attack precondition.
  char usersSpelling[4096], dataSpelling[4096];
  snprintf(usersSpelling, sizeof(usersSpelling), "%s/bundle", root);
  snprintf(dataSpelling, sizeof(dataSpelling),
           "/System/Volumes/Data%s/bundle", root);
  struct stat stA, stB;
  CHECK(stat(usersSpelling, &stA) == 0 && stat(dataSpelling, &stB) == 0,
        "firmlink fixture stat failed");
  CHECK(stA.st_dev == stB.st_dev && stA.st_ino == stB.st_ino,
        "host precondition broken: firmlink spellings are not the same vnode");

  // 1. Exact overlap hidden behind firmlink aliases: refuse.
  overlay = OverlayFileSystem_create(usersSpelling, dataSpelling);
  CHECK(!OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "firmlink exact-overlap not refused (R6-F0)");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // 2. Bundle inside save hidden behind firmlink aliases: the save root
  //    spelled through /Users physically contains the bundle spelled
  //    through the data volume.
  char usersRoot[4096], dataBundle[4096];
  snprintf(usersRoot, sizeof(usersRoot), "%s", root);
  snprintf(dataBundle, sizeof(dataBundle), "/System/Volumes/Data%s/bundle", root);
  overlay = OverlayFileSystem_create(dataBundle, usersRoot);
  CHECK(!OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "firmlink bundle-inside-save not refused (R6-F0)");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // 3. CONTROL: disjoint directories spelled through the same two
  //    namespaces are physically disjoint and must configure - validation
  //    must not degenerate into refusing every data-volume spelling.
  char dataSaveroot[4096];
  snprintf(dataSaveroot, sizeof(dataSaveroot), "/System/Volumes/Data%s/saveroot", root);
  overlay = OverlayFileSystem_create(usersSpelling, dataSaveroot);
  CHECK(OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "firmlink-spelled disjoint roots wrongly refused");
  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);

  // Fixture cleanup: the fixture lives in the genuinely shared /Users/Shared
  // scratch, so repeated runs must not accumulate litter there. The fixture
  // only ever holds these empty directories.
  char cleanupPath[4096];
  snprintf(cleanupPath, sizeof(cleanupPath), "%s/bundle", root);
  rmdir(cleanupPath);
  snprintf(cleanupPath, sizeof(cleanupPath), "%s/saveroot", root);
  rmdir(cleanupPath);
  rmdir(root);
#endif

  return true;
}


// Round-6 copy-on-write shadow pinning (rereview5 binary READWRITE hole):
// GML_FILE_BIN_READWRITE on a bundle-resident file must never mutate
// shipped content. The open shadows the bundle bytes into the save area
// first: initial content is the bundle content, writes persist in the save
// copy, subsequent reads observe the mutation through save-first
// precedence, and the bundle file stays byte-identical.
static bool test_binary_readwrite_copy_on_write(void) {
  char dirTemplate[] = "/tmp/overlay-cow-XXXXXX";
  char *root = mkdtemp(dirTemplate);
  CHECK(root != NULL, "cow fixture mkdtemp failed");
  char path[4096];
  char file[4096];
  join(path, sizeof(path), root, "bundle");
  CHECK(make_dir(path), "cow bundle mkdir failed");
  join(path, sizeof(path), root, "save");
  CHECK(make_dir(path), "cow save mkdir failed");
  join(file, sizeof(file), root, "bundle/inc.txt");
  CHECK(write_file(file, "original-content"), "seed cow include failed");

  OverlayFileSystem *overlay = OverlayFileSystem_create(
      (join(path, sizeof(path), root, "bundle"), path),
      (join(file, sizeof(file), root, "save"), file));
  char *includes[] = {"inc.txt"};
  CHECK(OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "cow fixture configuration refused");
  FileSystem *fs = (FileSystem *)overlay;
  FileSystemVtable *vt = fs->vtable;

  void *handle = vt->binaryOpen(fs, "inc.txt", GML_FILE_BIN_READWRITE);
  CHECK(handle != NULL, "cow: READWRITE open of declared include failed");
  if (handle != NULL) {
    // Initial content must be the bundle content (read-modify-write shape).
    char initial[32] = {0};
    int32_t got = vt->binaryRead(fs, handle, initial, 7);
    CHECK(got == 7 && strcmp(initial, "origina") == 0,
          "cow: initial content is not the bundle content");
    CHECK(vt->binarySeek(fs, handle, 0), "cow: seek back failed");
    int32_t wrote = vt->binaryWrite(fs, handle, "MUTATED", 7);
    CHECK(wrote == 7, "cow: write through shadowed handle failed");
    vt->binaryClose(fs, handle);
  }

  // The bundle file must be byte-identical; the mutation lives in the save
  // shadow only.
  join(file, sizeof(file), root, "bundle/inc.txt");
  FILE *probe = fopen(file, "rb");
  CHECK(probe != NULL, "cow: bundle file missing after READWRITE use");
  if (probe != NULL) {
    char buf[64] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, probe);
    (void)n;
    fclose(probe);
    CHECK(strcmp(buf, "original-content") == 0,
          "cow: bundle content was mutated through READWRITE (rereview5 hole)");
  }
  join(file, sizeof(file), root, "save/inc.txt");
  probe = fopen(file, "rb");
  CHECK(probe != NULL, "cow: shadow copy missing in save area");
  if (probe != NULL) {
    char buf[64] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, probe);
    (void)n;
    fclose(probe);
    CHECK(strncmp(buf, "MUTATED", 7) == 0,
          "cow: write did not land in the save shadow");
  }
  // Subsequent reads observe the mutated shadow through save-first precedence.
  char *contents = vt->readFileText(fs, "inc.txt");
  CHECK(contents != NULL && strncmp(contents, "MUTATED", 7) == 0,
        "cow: subsequent read does not observe the shadowed mutation");
  free(contents);

  // CONTROL: READWRITE on a nonexistent file creates empty in the save area.
  void *handle2 = vt->binaryOpen(fs, "fresh.bin", GML_FILE_BIN_READWRITE);
  CHECK(handle2 != NULL, "cow: READWRITE create-new failed");
  if (handle2 != NULL) {
    vt->binaryWrite(fs, handle2, "new", 3);
    vt->binaryClose(fs, handle2);
  }
  join(file, sizeof(file), root, "save/fresh.bin");
  probe = fopen(file, "rb");
  CHECK(probe != NULL, "cow: fresh READWRITE file not created in save area");
  if (probe != NULL)
    fclose(probe);
  join(file, sizeof(file), root, "bundle/fresh.bin");
  probe = fopen(file, "rb");
  CHECK(probe == NULL, "cow: fresh READWRITE file leaked into the bundle");
  if (probe != NULL)
    fclose(probe);

  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);
  return true;
}



#ifndef _WIN32
// R7-F0 (rereview6): POSIX hardlinks alias one inode under several pathnames,
// so disjoint roots do not imply disjoint file objects. A save file
// hardlinked to a bundle file is the same mutable vnode, and every mutable
// write surface must copy-break the alias before mutation: the write
// succeeds, the save file becomes an independent inode, and the bundle bytes
// stay pristine. Probes the truncating surfaces (writeFileText, binaryOpen
// WRITE), the in-place surface (binaryOpen READWRITE on an existing save
// copy) and binaryRewrite through a read handle, plus the over-refusal
// control: ordinary single-link save files must keep being written in place
// (same inode, no spurious copy).
static bool test_hardlink_copy_break(void) {
  char dirTemplate[] = "/tmp/overlay-hardlink-XXXXXX";
  char *root = mkdtemp(dirTemplate);
  CHECK(root != NULL, "hardlink fixture mkdtemp failed");
  char path[4096];
  char file[4096];
  join(path, sizeof(path), root, "bundle");
  CHECK(make_dir(path), "hardlink bundle mkdir failed");
  join(path, sizeof(path), root, "save");
  CHECK(make_dir(path), "hardlink save mkdir failed");
  join(file, sizeof(file), root, "bundle/inc.txt");
  CHECK(write_file(file, "bundle-original"), "seed hardlink include failed");
  join(file, sizeof(file), root, "bundle/inc2.txt");
  CHECK(write_file(file, "second-include"), "seed inc2 failed");

  char bundleInc[4096];
  char saveInc[4096];
  join(bundleInc, sizeof(bundleInc), root, "bundle/inc.txt");
  join(saveInc, sizeof(saveInc), root, "save/inc.txt");
  CHECK(link(bundleInc, saveInc) == 0, "hardlink fixture link() failed");

  OverlayFileSystem *overlay = OverlayFileSystem_create(
      (join(path, sizeof(path), root, "bundle"), path),
      (join(file, sizeof(file), root, "save"), file));
  char *includes[] = {"inc.txt", "inc2.txt"};
  CHECK(OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 2),
        "hardlink fixture configuration refused");
  FileSystem *fs = (FileSystem *)overlay;
  FileSystemVtable *vt = fs->vtable;

  struct stat bundleBefore;
  struct stat saveBefore;
  CHECK(stat(bundleInc, &bundleBefore) == 0 && stat(saveInc, &saveBefore) == 0,
        "hardlink fixture stat failed");
  CHECK(bundleBefore.st_ino == saveBefore.st_ino &&
            bundleBefore.st_dev == saveBefore.st_dev,
        "hardlink fixture precondition: not the same vnode");
  CHECK(saveBefore.st_nlink == 2, "hardlink fixture precondition: nlink != 2");

  // Surface 1: writeFileText (truncating write).
  CHECK(vt->writeFileText(fs, "inc.txt", "save-mutation"),
        "hardlink: writeFileText through save alias failed");
  FILE *probe = fopen(bundleInc, "rb");
  CHECK(probe != NULL, "hardlink: bundle file missing");
  if (probe != NULL) {
    char buf[64] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, probe);
    (void)n;
    fclose(probe);
    CHECK(strcmp(buf, "bundle-original") == 0,
          "hardlink: bundle content mutated through writeFileText "
          "(rereview6 hole)");
  }
  probe = fopen(saveInc, "rb");
  CHECK(probe != NULL, "hardlink: save copy missing after write");
  if (probe != NULL) {
    char buf[64] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, probe);
    (void)n;
    fclose(probe);
    CHECK(strcmp(buf, "save-mutation") == 0,
          "hardlink: write did not land in the save copy");
  }
  struct stat bundleAfter;
  struct stat saveAfter;
  CHECK(stat(bundleInc, &bundleAfter) == 0 && stat(saveInc, &saveAfter) == 0,
        "hardlink: post-write stat failed");
  CHECK(bundleAfter.st_ino == bundleBefore.st_ino,
        "hardlink: bundle inode itself was replaced (unexpected)");
  CHECK(saveAfter.st_ino != bundleBefore.st_ino,
        "hardlink: save alias was not copy-broken to an independent inode");

  // Surface 2: binaryOpen READWRITE on an existing save-resident hardlink
  // (the reviewer's exact repro path).
  remove(saveInc);
  CHECK(link(bundleInc, saveInc) == 0, "hardlink relink for READWRITE failed");
  void *handle = vt->binaryOpen(fs, "inc.txt", GML_FILE_BIN_READWRITE);
  CHECK(handle != NULL, "hardlink: READWRITE open through save alias failed");
  if (handle != NULL) {
    CHECK(vt->binaryWrite(fs, handle, "XY", 2) == 2,
          "hardlink: binaryWrite failed");
    vt->binaryClose(fs, handle);
  }
  probe = fopen(bundleInc, "rb");
  CHECK(probe != NULL, "hardlink: bundle file missing after READWRITE");
  if (probe != NULL) {
    char buf[64] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, probe);
    (void)n;
    fclose(probe);
    CHECK(strcmp(buf, "bundle-original") == 0,
          "hardlink: bundle content mutated through binary READWRITE "
          "(rereview6 hole)");
  }
  CHECK(stat(saveInc, &saveAfter) == 0 &&
            saveAfter.st_ino != bundleBefore.st_ino,
        "hardlink: READWRITE did not copy-break the save alias");

  // Surface 3: binaryOpen WRITE (truncating).
  remove(saveInc);
  CHECK(link(bundleInc, saveInc) == 0, "hardlink relink for WRITE failed");
  handle = vt->binaryOpen(fs, "inc.txt", GML_FILE_BIN_WRITE);
  CHECK(handle != NULL, "hardlink: WRITE open through save alias failed");
  if (handle != NULL) {
    vt->binaryWrite(fs, handle, "zz", 2);
    vt->binaryClose(fs, handle);
  }
  probe = fopen(bundleInc, "rb");
  CHECK(probe != NULL, "hardlink: bundle file missing after WRITE");
  if (probe != NULL) {
    char buf[64] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, probe);
    (void)n;
    fclose(probe);
    CHECK(strcmp(buf, "bundle-original") == 0,
          "hardlink: bundle content mutated through binary WRITE "
          "(rereview6 hole)");
  }

  // Surface 4: binaryRewrite on a READ handle whose backing is the bundle
  // copy itself (no save copy exists for inc2.txt): truncation is a
  // mutation, so it must create an empty save-area file and leave the
  // bundle byte-identical - never open the bundle path "wb+".
  char bundleInc2[4096];
  char saveInc2[4096];
  join(bundleInc2, sizeof(bundleInc2), root, "bundle/inc2.txt");
  join(saveInc2, sizeof(saveInc2), root, "save/inc2.txt");
  handle = vt->binaryOpen(fs, "inc2.txt", GML_FILE_BIN_READ);
  CHECK(handle != NULL, "hardlink: READ open of inc2 failed");
  if (handle != NULL) {
    vt->binaryRewrite(fs, handle);
    vt->binaryWrite(fs, handle, "rw", 2);
    vt->binaryClose(fs, handle);
  }
  probe = fopen(bundleInc2, "rb");
  CHECK(probe != NULL, "hardlink: inc2 bundle file missing after rewrite");
  if (probe != NULL) {
    char buf[64] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, probe);
    (void)n;
    fclose(probe);
    CHECK(strcmp(buf, "second-include") == 0,
          "hardlink: bundle content truncated by rewrite through read handle");
  }
  probe = fopen(saveInc2, "rb");
  CHECK(probe != NULL,
        "hardlink: rewrite did not land in the save area at all");
  if (probe != NULL) {
    char buf[8] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, probe);
    (void)n;
    fclose(probe);
    CHECK(strcmp(buf, "rw") == 0,
          "hardlink: rewrite+write content wrong in save area");
  }

  // Over-refusal control: an ordinary single-link save file must be written
  // in place - same inode, no spurious copy.
  char savePlain[4096];
  join(savePlain, sizeof(savePlain), root, "save/plain.txt");
  CHECK(write_file(savePlain, "first"), "seed plain save file failed");
  struct stat plainBefore;
  CHECK(stat(savePlain, &plainBefore) == 0, "plain stat failed");
  CHECK(vt->writeFileText(fs, "plain.txt", "second"),
        "hardlink: ordinary writeFileText failed");
  struct stat plainAfter;
  CHECK(stat(savePlain, &plainAfter) == 0, "plain post-stat failed");
  CHECK(plainAfter.st_ino == plainBefore.st_ino,
        "hardlink: ordinary single-link save file was unnecessarily copied");

  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);
  return true;
}

// R7-F1 (rereview6): the copy-on-write shadow install must be atomic. A
// failed copy - here forced by a process file-size limit mid-copy - must
// leave NO file at the save path and no temporary residue, because
// save-first precedence treats mere existence as authoritative and a
// truncated shadow would silently become the readable content. Subsequent
// reads must still observe the bundle bytes.
static bool test_cow_atomic_install(void) {
  char dirTemplate[] = "/tmp/overlay-cowatomic-XXXXXX";
  char *root = mkdtemp(dirTemplate);
  CHECK(root != NULL, "cowatomic fixture mkdtemp failed");
  char path[4096];
  char file[4096];
  join(path, sizeof(path), root, "bundle");
  CHECK(make_dir(path), "cowatomic bundle mkdir failed");
  join(path, sizeof(path), root, "save");
  CHECK(make_dir(path), "cowatomic save mkdir failed");

  // 16 KiB include, larger than the 4096-byte write limit below.
  char big[16385];
  memset(big, 'A', 16384);
  big[16384] = '\0';
  join(file, sizeof(file), root, "bundle/inc.txt");
  CHECK(write_file(file, big), "cowatomic seed include failed");

  OverlayFileSystem *overlay = OverlayFileSystem_create(
      (join(path, sizeof(path), root, "bundle"), path),
      (join(file, sizeof(file), root, "save"), file));
  char *includes[] = {"inc.txt"};
  CHECK(OverlayFileSystem_configureHermeticSaveReads(overlay, includes, 1),
        "cowatomic fixture configuration refused");
  FileSystem *fs = (FileSystem *)overlay;
  FileSystemVtable *vt = fs->vtable;

  struct rlimit savedLimit;
  CHECK(getrlimit(RLIMIT_FSIZE, &savedLimit) == 0, "getrlimit failed");
  struct rlimit tight = savedLimit;
  tight.rlim_cur = 4096;
  signal(SIGXFSZ, SIG_IGN);
  CHECK(setrlimit(RLIMIT_FSIZE, &tight) == 0, "setrlimit tight failed");
  void *handle = vt->binaryOpen(fs, "inc.txt", GML_FILE_BIN_READWRITE);
  struct rlimit restore = savedLimit;
  setrlimit(RLIMIT_FSIZE, &restore);
  CHECK(handle == NULL,
        "cowatomic: faulted copy open should fail, got a handle");
  if (handle != NULL)
    vt->binaryClose(fs, handle);

  // No authoritative truncated shadow: nothing at the save path at all.
  char saveInc[4096];
  join(saveInc, sizeof(saveInc), root, "save/inc.txt");
  struct stat probe;
  CHECK(stat(saveInc, &probe) != 0,
        "cowatomic: failed copy left a truncated authoritative save file "
        "(rereview6 hole)");

  // No temporary residue either: the save directory must be empty.
  char saveDir[4096];
  join(saveDir, sizeof(saveDir), root, "save");
  DIR *dir = opendir(saveDir);
  CHECK(dir != NULL, "cowatomic: save dir unreadable");
  int entries = 0;
  if (dir != NULL) {
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
      if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0)
        entries++;
    }
    closedir(dir);
  }
  CHECK(entries == 0, "cowatomic: failed copy left temporary residue");

  // Reads still observe the complete bundle bytes.
  char *contents = vt->readFileText(fs, "inc.txt");
  CHECK(contents != NULL && strlen(contents) == 16384,
        "cowatomic: post-failure reads do not observe the bundle content");
  free(contents);

  // Control: with the limit lifted the shadow install succeeds completely.
  handle = vt->binaryOpen(fs, "inc.txt", GML_FILE_BIN_READWRITE);
  CHECK(handle != NULL, "cowatomic: unfaulted open failed");
  if (handle != NULL) {
    char initial[4] = {0};
    CHECK(vt->binaryRead(fs, handle, initial, 3) == 3 &&
              strcmp(initial, "AAA") == 0,
          "cowatomic: shadow initial content wrong");
    vt->binaryClose(fs, handle);
  }
  CHECK(stat(saveInc, &probe) == 0 && probe.st_size == 16384,
        "cowatomic: successful copy did not install the complete shadow");

  OverlayFileSystem_destroy((OverlayFileSystem *)overlay);
  return true;
}
#endif // _WIN32

#ifdef _WIN32
static bool test_hardlink_copy_break(void) { return true; }
static bool test_cow_atomic_install(void) { return true; }
#endif

int main(void) {
  bool ok = true;
  ok = test_legacy_semantics_unchanged() && ok;
  ok = test_hermetic_undeclared_hidden() && ok;
  ok = test_hermetic_backslash_normalization() && ok;
  ok = test_hermetic_listing_filtered() && ok;
  ok = test_hermetic_writes_and_absolute() && ok;
  ok = test_traversal_and_symlink_containment() && ok;
  ok = test_relative_root_prefix_containment() && ok;
  ok = test_parent_relative_root_roundtrips() && ok;
  ok = test_parent_only_root_containment() && ok;
  ok = test_overlap_root_validation() && ok;
  ok = test_firmlink_vnode_identity() && ok;
  ok = test_binary_readwrite_copy_on_write() && ok;
  ok = test_hardlink_copy_break() && ok;
  ok = test_cow_atomic_install() && ok;

  if (!ok)
    return 1;
  printf("PASS test_overlay_hermetic\n");
  return 0;
}
