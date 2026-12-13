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

int main(void) {
  bool ok = true;
  ok = test_legacy_semantics_unchanged() && ok;
  ok = test_hermetic_undeclared_hidden() && ok;
  ok = test_hermetic_backslash_normalization() && ok;
  ok = test_hermetic_listing_filtered() && ok;
  ok = test_hermetic_writes_and_absolute() && ok;

  if (!ok)
    return 1;
  printf("PASS test_overlay_hermetic\n");
  return 0;
}
