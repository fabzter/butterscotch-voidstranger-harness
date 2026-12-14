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

int main(void) {
  bool ok = true;
  ok = test_legacy_semantics_unchanged() && ok;
  ok = test_hermetic_undeclared_hidden() && ok;
  ok = test_hermetic_backslash_normalization() && ok;
  ok = test_hermetic_listing_filtered() && ok;
  ok = test_hermetic_writes_and_absolute() && ok;
  ok = test_traversal_and_symlink_containment() && ok;
  ok = test_relative_root_prefix_containment() && ok;

  if (!ok)
    return 1;
  printf("PASS test_overlay_hermetic\n");
  return 0;
}
