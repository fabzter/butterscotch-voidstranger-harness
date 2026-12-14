#include "overlay_file_system.h"
#include "stb_ds.h"
#include "utils.h"

#include "stdio_compat.h"
#include "string_compat.h"
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#define overlayMkdir(path) _mkdir(path)
#define overlayRmdir(path) _rmdir(path)
#else
#include <dirent.h>
#include <unistd.h>
#define overlayMkdir(path) mkdir((path), 0777)
#define overlayRmdir(path) rmdir(path)
#endif

#if defined(_MSC_VER) && !defined(S_ISDIR)
#define S_ISDIR(mode) (((mode) & S_IFMT) == S_IFDIR)
#endif

// ===[ Helpers ]===

// Replaces all backslashes (\) with forward slashes (/) in a path string.
// (dealing with windows paths)
static inline char *normalizePath(const char *path) {
  if (path == nullptr)
    return nullptr;
  char *normalized = safeStrdup(path);
  for (int i = 0; normalized[i] != '\0'; i++) {
    if (normalized[i] == '\\') {
      normalized[i] = '/';
    }
  }
  // Canonicalize redundant leading "./" segments away (a lone "." becomes the
  // empty root). Include-file declarations and game-supplied paths must agree
  // on one canonical relative form or hermetic parent-directory matching
  // misfires.
  while (normalized[0] == '.' &&
         (normalized[1] == '/' || normalized[1] == '\0')) {
    size_t skip = normalized[1] == '/' ? 2 : 1;
    memmove(normalized, normalized + skip, strlen(normalized) - skip + 1);
  }
  return normalized;
}

// Lexically canonicalizes a normalized (slash-unified) RELATIVE path:
// collapses duplicate slashes and "." segments and resolves interior ".."
// pairs. Returns nullptr when the path would escape its root (a ".." with no
// preceding component to pop). The result never contains leading/trailing
// slashes, duplicate separators, or any "." / ".." component, so a joined
// root + canonical path is CONTAINED in that root structurally - string
// concatenation can no longer smuggle traversal into either the save area or
// the bundle probe.
// Lexical normalization with POSIX normpath semantics for relative paths:
// empty and '.' components drop; '..' cancels the nearest preceding NORMAL
// component when one exists; '..' components with nothing left to cancel are
// preserved literally at the front. The canonical form never carries a
// trailing separator, including when a terminal '..' pop rewinds over one.
// *outEscapes reports whether the canonical form begins with a preserved
// '..' - i.e. the input lexically escapes the reference root it is resolved
// against. Returns nullptr only for absurdly deep inputs, which are refused
// rather than silently truncated. The write cursor never overtakes the read
// cursor, so the in-place compaction into a copy of the input is safe.
static char *canonicalizeNormalize(const char *normalized, bool *outEscapes) {
  if (outEscapes)
    *outEscapes = false;
  if (normalized == nullptr)
    return nullptr;
  char *result = safeStrdup(normalized);
  size_t componentOffsets[64];
  bool componentIsParent[64];
  size_t depth = 0;
  size_t writeLen = 0;
  bool overflow = false;
  const char *cursor = normalized;
  while (*cursor != '\0' && !overflow) {
    while (*cursor == '/')
      cursor++;
    if (*cursor == '\0')
      break;
    const char *start = cursor;
    while (*cursor != '\0' && *cursor != '/')
      cursor++;
    size_t len = (size_t)(cursor - start);
    if (len == 1 && start[0] == '.')
      continue;
    if (len == 2 && start[0] == '.' && start[1] == '.') {
      if (depth > 0 && !componentIsParent[depth - 1]) {
        depth--;
        writeLen = componentOffsets[depth];
        // The separator that preceded the popped component belongs to the
        // popped context, not to what precedes it: drop it so a terminal
        // pop cannot leave a trailing slash (e.g. 'x/../' canonicalizes to
        // the empty form, and 'a/x/../' to 'a').
        if (writeLen > 0 && result[writeLen - 1] == '/')
          writeLen--;
        continue;
      }
      // Nothing cancellable precedes this '..': preserve it literally so
      // paths legitimately located above the reference root (round-tripped
      // resolver output for parent-relative roots, roots themselves
      // spelled with traversal) keep a canonical keyable form.
      if (depth >= 64) {
        overflow = true;
        break;
      }
      if (writeLen != 0 && result[writeLen - 1] != '/')
        result[writeLen++] = '/';
      componentOffsets[depth] = writeLen;
      componentIsParent[depth] = true;
      memmove(result + writeLen, "..", 2);
      writeLen += 2;
      depth++;
      continue;
    }
    if (depth >= 64) {
      // Absurdly deep paths are not legitimate game asset paths; refuse
      // them rather than silently truncating containment accounting.
      overflow = true;
      break;
    }
    if (writeLen != 0 && result[writeLen - 1] != '/')
      result[writeLen++] = '/';
    componentOffsets[depth] = writeLen;
    componentIsParent[depth] = false;
    memmove(result + writeLen, start, len);
    writeLen += len;
    depth++;
  }
  if (overflow) {
    free(result);
    return nullptr;
  }
  result[writeLen] = '\0';
  if (outEscapes)
    *outEscapes = depth > 0 && componentIsParent[0];
  return result;
}


// Strict form for logical caller input: any path that lexically escapes its
// reference root is refused. All upward navigation that stays at or below
// the root canonicalizes fine; only net escapes are rejected.
static char *canonicalizeRelativePath(const char *normalized) {
  bool escapes = false;
  char *canonical = canonicalizeNormalize(normalized, &escapes);
  if (canonical != nullptr && escapes) {
    free(canonical);
    return nullptr;
  }
  return canonical;
}


static bool isAbsolute(const char *path);

// Canonical comparison key for an overlay root, or nullptr when the fast path
// can never fire for it: absolute roots (every candidate reaching the fast
// path is relative and can never canonically sit inside an absolute root).
// Non-absolute roots key through the LENIENT normalizer so root spellings
// that legitimately involve upward navigation ('../save', 'oddsave/x/..')
// still produce a canonical key in the same canonical form the round-trip
// recognition pass canonicalizes resolver output into. Dot roots key to the
// empty string, which the matcher treats as no-match. The key has no
// trailing slash: the normalizer strips separators left behind by terminal
// '..' cancellation.
static char *canonicalRootKey(const char *rootWithTrailingSlash) {
  if (isAbsolute(rootWithTrailingSlash))
    return nullptr;
  char *copy = safeStrdup(rootWithTrailingSlash);
  size_t len = strlen(copy);
  while (len > 0 && copy[len - 1] == '/')
    copy[--len] = '\0';
  char *canonical = canonicalizeNormalize(copy, nullptr);
  free(copy);
  return canonical;
}

// When a canonicalized relative candidate canonically sits inside a canonical
// root, returns a heap-allocated copy of the REMAINDER after the root prefix
// (the empty string when the candidate is the root itself). Otherwise nullptr.
// The comparison is component-boundary exact: root "relsave" matches
// "relsave/x" but never "relsave-other/x".
static char *matchCanonicalRoot(const char *canonical,
                                const char *canonicalRoot) {
  if (canonicalRoot == nullptr || canonicalRoot[0] == '\0')
    return nullptr;
  size_t rootLen = strlen(canonicalRoot);
  if (strcmp(canonical, canonicalRoot) == 0)
    return safeStrdup("");
  if (strncmp(canonical, canonicalRoot, rootLen) == 0 &&
      canonical[rootLen] == '/')
    return safeStrdup(canonical + rootLen + 1);
  return nullptr;
}

// Round-trip strip with containment revalidation. Lexical prefix matching is
// only sound when the canonical root ends in a NORMAL component: a canonical
// candidate extending such a root cannot continue with '..' because that
// component would already have cancelled the normal tail during
// canonicalization. A canonical root consisting solely of preserved parent
// components ('..', '../..') ends in a parent component instead, so deeper
// upward paths like '../../outside/x' lexically extend it without being
// contained in it: stripping the key leaves a remainder that itself begins
// with '..', which BY CONSTRUCTION escapes the denoted root (the remainder
// is the candidate's canonical form relative to the root). Such a match is
// a false positive, not a round-trip: drop it so the candidate falls
// through to logical validation, where the escape refusal applies. Roots
// spelled '..' arise in practice - launching 'engine ../data.win' yields a
// parent-only bundle dirname - so they must stay usable for their
// legitimate shallow round-trips ('..' + ordinary filename) while deeper
// upward input is refused.
static char *matchRoundTripRoot(const char *canonical,
                                const char *canonicalRoot) {
  char *remainder = matchCanonicalRoot(canonical, canonicalRoot);
  if (remainder != nullptr && remainder[0] == '.' && remainder[1] == '.' &&
      (remainder[2] == '\0' || remainder[2] == '/')) {
    free(remainder);
    return nullptr;
  }
  return remainder;
}

// Save-side symlink containment. The save area is a harness- or user-controlled
// mutable-state root that never legitimately contains symlinks, while the
// bundle side deliberately MAY (verified-donor staging symlinks the pinned
// payload into per-run directories). Therefore: any SYMLINK component at or
// below the save root refuses the operation - reads treat the target as
// nonexistent, writes/deletes/renames fail - regardless of where the link
// points. Components above the root are trusted because the root itself is
// configuration, not attacker-controlled content. Windows has no portable
// lstat; there the check degrades to lexical containment only.
static bool saveSideSymlinkEscape(const char *saveRootWithSlash,
                                  const char *joinedPath) {
#ifdef _WIN32
  (void)saveRootWithSlash;
  (void)joinedPath;
  return false;
#else
  size_t rootLen = strlen(saveRootWithSlash);
  if (strncmp(joinedPath, saveRootWithSlash, rootLen) != 0)
    return false;
  // lstat every existing component below the root. The first missing
  // component ends the walk: nothing beyond it can exist either.
  char probe[1024];
  size_t joinedLen = strlen(joinedPath);
  if (joinedLen >= sizeof(probe))
    return true;
  memcpy(probe, joinedPath, joinedLen + 1);
  for (size_t i = rootLen; i <= joinedLen; i++) {
    if (probe[i] != '/' && probe[i] != '\0')
      continue;
    char saved = probe[i];
    probe[i] = '\0';
    struct stat st;
    if (lstat(probe, &st) != 0) {
      probe[i] = saved;
      break;
    }
    if (S_ISLNK(st.st_mode)) {
      probe[i] = saved;
      return true;
    }
    probe[i] = saved;
  }
  return false;
#endif
}

static bool isAbsolute(const char *path) {
  return path != nullptr && path[0] == '/';
}

// Joins basePath (assumed to end with '/') with a relative path. Absolute
// inputs pass through as-is. Returns a heap-allocated string the caller must
// free.
static char *joinPath(const char *basePath, const char *normalizedPath) {
  if (isAbsolute(normalizedPath)) {
    // Absolute paths are passed through verbatim.
    return safeStrdup(normalizedPath);
  }
  size_t baseLen = strlen(basePath);
  size_t relLen = strlen(normalizedPath);
  char *full = (char *)safeMalloc(baseLen + relLen + 1);
  memcpy(full, basePath, baseLen);
  memcpy(full + baseLen, normalizedPath, relLen);
  full[baseLen + relLen] = '\0';
  return full;
}

static bool pathExists(const char *fullPath) {
  struct stat st;
  return stat(fullPath, &st) == 0;
}

// Returns true when the normalized relative path may fall back to the bundle
// copy on reads. In legacy mode every relative path may; in hermetic mode only
// declared Included Files may.
static bool overlayBundleFallbackAllowed(OverlayFileSystem *ofs,
                                         const char *normalized) {
  if (!ofs->hermeticSaveReads)
    return true;
  return shgeti(ofs->bundleIncludeFiles, (char *)normalized) >= 0;
}

// Returns a heap-allocated full path for reads, or nullptr when the relative
// input is rejected (escaping root traversal). Absolute inputs pass through
// as-is. For relative inputs, savePath wins if the file exists there, else
// bundlePath. A symlinked save-side copy is treated as nonexistent: the save
// area never legitimately contains symlinks, so one can only be a containment
// escape attempt. Bundle-side symlinks are deliberately followed because
// verified-donor staging symlinks the pinned payload into per-run dirs.
static char *resolveForRead(OverlayFileSystem *ofs, const char *relativePath) {
  char *normalized = normalizePath(relativePath);
  if (normalized == nullptr)
    return nullptr;
  if (isAbsolute(normalized))
    return normalized;

  bool lexicallyEscapes = false;
  char *canonical = canonicalizeNormalize(normalized, &lexicallyEscapes);
  free(normalized);
  if (canonical == nullptr)
    return nullptr;

  // Already-resolved round-trips: resolution output for a RELATIVE root is
  // itself relative and re-enters here as input. Recognize it by canonical
  // containment, never by raw lexical prefix and never by refusing upward
  // navigation before matching: canonicalization is lenient normpath, so a
  // parent-relative root's own output ('../save/present.txt' when the save
  // folder is '../save') matches its canonical key ('../save'), while
  // traversal disguised behind a root prefix (the R2-F1 escape, e.g.
  // "relsave/../relbundle/loose.txt") collapses AWAY from the root and
  // fails every key. Whatever no key matches is logical input, where any
  // lexical escape past the reference root is refused: the traversal
  // discipline is unchanged for non-contained paths. Stripping the root
  // and re-resolving the remainder as a logical path applies save-side
  // symlink containment and hermetic positive-list filtering uniformly to
  // round-tripped paths.
  char *remainder = matchRoundTripRoot(canonical, ofs->saveCanonicalRoot);
  if (remainder == nullptr)
    remainder = matchRoundTripRoot(canonical, ofs->bundleCanonicalRoot);
  if (remainder != nullptr) {
    free(canonical);
    canonical = remainder;
  } else if (lexicallyEscapes) {
    free(canonical);
    return nullptr;
  }

  char *saveFull = joinPath(ofs->savePath, canonical);
  if (saveSideSymlinkEscape(ofs->savePath, saveFull)) {
    // A symlink anywhere inside the save area is a containment violation:
    // refuse the read outright rather than returning a path fopen would
    // happily follow outside the sandbox.
    free(saveFull);
    free(canonical);
    return nullptr;
  }
  if (pathExists(saveFull)) {
    free(canonical);
    return saveFull;
  }

  if (!overlayBundleFallbackAllowed(ofs, canonical)) {
    // The bundle copy, when one exists, is being actively hidden. That is
    // either a loose mutable-state contaminant (the P1a incident class) or a
    // legitimate shipped file the launcher failed to declare with
    // --bundle-include-file. Warn once per path so both classes are observable
    // without spamming per-frame probes.
    char *bundleProbe = joinPath(ofs->bundlePath, canonical);
    bool bundleHasCopy = pathExists(bundleProbe);
    free(bundleProbe);
    if (bundleHasCopy &&
        shgeti(ofs->hermeticWarnedPaths, (char *)canonical) < 0) {
      logWarn(
          "hermetic save-area reads: hiding bundle file '%s' (not declared via "
          "--bundle-include-file; the save folder is the exclusive read "
          "area)\n",
          canonical);
      shput(ofs->hermeticWarnedPaths, canonical, true);
    }
    free(canonical);
    return saveFull;
  }

  free(saveFull);
  char *bundleFull = joinPath(ofs->bundlePath, canonical);
  free(canonical);
  return bundleFull;
}

// Returns a heap-allocated full path for writes, or nullptr when the write is
// rejected: escaping root traversal, or any symlink component at or below the
// save root (a symlinked save directory would otherwise redirect the write
// outside the sandbox). Absolute inputs pass through as-is.
static char *resolveForWrite(OverlayFileSystem *ofs, const char *relativePath) {
  char *normalized = normalizePath(relativePath);
  if (normalized == nullptr)
    return nullptr;
  if (isAbsolute(normalized))
    return normalized;

  bool lexicallyEscapes = false;
  char *canonical = canonicalizeNormalize(normalized, &lexicallyEscapes);
  free(normalized);
  if (canonical == nullptr)
    return nullptr;

  // Already-resolved round-trips: resolution output for a RELATIVE root is
  // itself relative and re-enters here as input. Recognize it by canonical
  // containment, never by raw lexical prefix and never by refusing upward
  // navigation before matching: canonicalization is lenient normpath, so a
  // parent-relative root's own output ('../save/present.txt' when the save
  // folder is '../save') matches its canonical key ('../save'), while
  // traversal disguised behind a root prefix (the R2-F1 escape, e.g.
  // "relsave/../relbundle/loose.txt") collapses AWAY from the root and
  // fails every key. Whatever no key matches is logical input, where any
  // lexical escape past the reference root is refused: the traversal
  // discipline is unchanged for non-contained paths. Stripping the root
  // and re-resolving the remainder as a logical path applies save-side
  // symlink containment and hermetic positive-list filtering uniformly to
  // round-tripped paths.
  char *remainder = matchRoundTripRoot(canonical, ofs->saveCanonicalRoot);
  if (remainder == nullptr)
    remainder = matchRoundTripRoot(canonical, ofs->bundleCanonicalRoot);
  if (remainder != nullptr) {
    free(canonical);
    canonical = remainder;
  } else if (lexicallyEscapes) {
    free(canonical);
    return nullptr;
  }

  char *full = joinPath(ofs->savePath, canonical);
  free(canonical);
  if (saveSideSymlinkEscape(ofs->savePath, full)) {
    logWarn("save-area write refused: '%s' crosses a symlink inside the save "
            "area, which never legitimately contains symlinks\n",
            full);
    free(full);
    return nullptr;
  }
  return full;
}

// mkdir -p for the parent directory of fullPath. Used so writes to nested save
// paths work without the caller having to pre-create the directory tree.
static void ensureParentDir(const char *fullPath) {
  char buf[1024];
  size_t len = strlen(fullPath);
  if (len >= sizeof(buf))
    return;
  memcpy(buf, fullPath, len + 1);
  char *lastSlash = strrchr(buf, '/');
  if (lastSlash == nullptr || lastSlash == buf)
    return;
  *lastSlash = '\0';
  // Walk forward, creating each component.
  for (size_t i = 1; len > i; i++) {
    if (buf[i] == '/') {
      buf[i] = '\0';
      overlayMkdir(buf);
      buf[i] = '/';
    }
  }
  overlayMkdir(buf);
}

// Stream-copy srcPath's bytes to a temporary sibling of dstPath and
// atomically rename the result over dstPath. Observers never see a partially
// copied file at the destination: a failed copy (write error, read error,
// close error, process kill) leaves either the previous destination or no
// destination at all, never a truncated one, and the partial temporary is
// unlinked on every failure path. This atomicity is load-bearing because
// save-first precedence treats the mere existence of a save copy as
// authoritative: a truncated shadow left behind by a failed copy would
// silently become the readable content. srcPath may equal dstPath (the
// hardlink copy-break below copies a file over its own directory entry):
// the source bytes are fully streamed into the sibling before the rename
// replaces the entry.
static bool copyFileBytesAtomic(const char *srcPath, const char *dstPath) {
  struct stat srcStat;
  if (stat(srcPath, &srcStat) != 0)
    return false;

  size_t dstLen = strlen(dstPath);
  char *tempPath = (char *)safeMalloc(dstLen + 32);
  memcpy(tempPath, dstPath, dstLen);
  memcpy(tempPath + dstLen, ".cowtmp.XXXXXX", 15);

  FILE *in = fopen(srcPath, "rb");
  if (in == nullptr) {
    free(tempPath);
    return false;
  }

  FILE *out = nullptr;
#ifdef _WIN32
  // Best-effort fallback: no mkstemp/fchmod on Windows. _mktemp does not
  // create the file, so the fopen below is the creation point.
  if (_mktemp(tempPath) != nullptr)
    out = fopen(tempPath, "wb");
#else
  int tempFd = mkstemp(tempPath);
  if (tempFd >= 0) {
    // The shadow must stay owner-writable (it is opened r+b and mutated in
    // place) even when the source was read-only; other bits follow the source.
    fchmod(tempFd, (srcStat.st_mode & 0777) | 0600);
    out = fdopen(tempFd, "wb");
    if (out == nullptr)
      close(tempFd);
  }
#endif
  if (out == nullptr) {
    fclose(in);
    remove(tempPath);
    free(tempPath);
    return false;
  }

  char buffer[8192];
  bool ok = true;
  while (true) {
    size_t n = fread(buffer, 1, sizeof(buffer), in);
    if (n > 0 && fwrite(buffer, 1, n, out) != n) {
      ok = false;
      break;
    }
    if (n < sizeof(buffer)) {
      if (ferror(in))
        ok = false;
      break;
    }
  }
  if (fclose(out) != 0)
    ok = false;
  fclose(in);
  if (!ok) {
    remove(tempPath);
    free(tempPath);
    return false;
  }

#ifdef _WIN32
  bool renamed = MoveFileExA(tempPath, dstPath, MOVEFILE_REPLACE_EXISTING) != 0;
#else
  // rename(2) within one directory is atomic, so observers only ever see the
  // complete copy or the prior state.
  bool renamed = rename(tempPath, dstPath) == 0;
#endif
  if (!renamed) {
    remove(tempPath);
    free(tempPath);
    return false;
  }
  free(tempPath);
  return true;
}

// POSIX hardlinks alias one inode under several pathnames, so root
// disjointness does NOT imply file-object disjointness: a save-area file
// hardlinked to a bundle file is the same mutable vnode, and any in-place
// mutation through the save alias - a truncating "wb" open just as much as
// an "r+b" write - rewrites bundle-visible content. Before any mutable
// surface touches a save file in place, a multi-linked file is therefore
// copy-broken: atomically replaced by an independent inode holding the same
// bytes, so the write succeeds while physical isolation is preserved. The
// check is deliberately conservative (st_nlink > 1 rather than proving
// sharing with bundle content, which has no distinguishable target text)
// because hardlink aliasing is as illegitimate inside the save area as the
// symlink aliasing the resolver already refuses. Returns true when the path
// is safe to mutate in place: absent (creation always makes a fresh inode),
// single-linked, or successfully broken; false - a loud write refusal -
// when the break itself fails.
static bool breakHardlinkAlias(const char *path) {
  struct stat probe;
  if (stat(path, &probe) != 0)
    return true;
  if (!S_ISREG(probe.st_mode) || probe.st_nlink <= 1)
    return true;
  if (copyFileBytesAtomic(path, path))
    return true;
  logWarn("save-area write refused: '%s' is hardlinked (st_nlink=%ld) and "
          "copy-breaking it failed; mutating it in place could rewrite "
          "content shared outside the save area\n",
          path, (long)probe.st_nlink);
  return false;
}


// ===[ Vtable Implementations ]===

// Resolves a path in the "working_directory" convention (That is, it uses the
// bundle folder when resolving)
static char *overlayResolvePath(FileSystem *fs, const char *relativePath) {
  OverlayFileSystem *ofs = (OverlayFileSystem *)fs;
  char *normalized = normalizePath(relativePath);
  if (normalized == nullptr)
    return nullptr;
  if (isAbsolute(normalized))
    return normalized;

  bool lexicallyEscapes = false;
  char *canonical = canonicalizeNormalize(normalized, &lexicallyEscapes);
  free(normalized);
  if (canonical == nullptr)
    return nullptr;

  // Already-resolved round-trips: resolution output for a RELATIVE root is
  // itself relative and re-enters here as input. Recognize it by canonical
  // containment, never by raw lexical prefix and never by refusing upward
  // navigation before matching: canonicalization is lenient normpath, so a
  // parent-relative root's own output ('../save/present.txt' when the save
  // folder is '../save') matches its canonical key ('../save'), while
  // traversal disguised behind a root prefix (the R2-F1 escape, e.g.
  // "relsave/../relbundle/loose.txt") collapses AWAY from the root and
  // fails every key. Whatever no key matches is logical input, where any
  // lexical escape past the reference root is refused: the traversal
  // discipline is unchanged for non-contained paths. Stripping the root
  // and re-resolving the remainder as a logical path applies save-side
  // symlink containment and hermetic positive-list filtering uniformly to
  // round-tripped paths.
  char *remainder = matchRoundTripRoot(canonical, ofs->saveCanonicalRoot);
  if (remainder == nullptr)
    remainder = matchRoundTripRoot(canonical, ofs->bundleCanonicalRoot);
  if (remainder != nullptr) {
    free(canonical);
    canonical = remainder;
  } else if (lexicallyEscapes) {
    free(canonical);
    return nullptr;
  }

  if (!ofs->hermeticSaveReads) {
    char *full = joinPath(ofs->bundlePath, canonical);
    free(canonical);
    return full;
  }

  // Hermetic mode: resolvePath is a READ side channel - consumers open the
  // returned path directly (video decoder, audio streams, audio groups), so
  // the positive-list invariant must be enforced here exactly as in
  // resolveForRead: save area when a copy exists there, bundle only for
  // declared Included Files, and a nonexistent save-side path otherwise.
  // (working_directory, the empty path, resolves to the save root in hermetic
  // mode; that is the sandboxed-run GameMaker convention and keeps later
  // string-concatenated reads inside the overlay.)
  char *saveFull = joinPath(ofs->savePath, canonical);
  if (saveSideSymlinkEscape(ofs->savePath, saveFull)) {
    free(saveFull);
    free(canonical);
    return nullptr;
  }
  if (pathExists(saveFull)) {
    free(canonical);
    return saveFull;
  }
  if (overlayBundleFallbackAllowed(ofs, canonical)) {
    free(saveFull);
    char *bundleFull = joinPath(ofs->bundlePath, canonical);
    free(canonical);
    return bundleFull;
  }
  free(canonical);
  return saveFull;
}

static bool overlayFileExists(FileSystem *fs, const char *relativePath) {
  char *fullPath = resolveForRead((OverlayFileSystem *)fs, relativePath);
  if (fullPath == nullptr)
    return false;
  bool exists = pathExists(fullPath);
  free(fullPath);
  return exists;
}

static char *overlayReadFileText(FileSystem *fs, const char *relativePath) {
  char *fullPath = resolveForRead((OverlayFileSystem *)fs, relativePath);
  if (fullPath == nullptr)
    return nullptr;
  FILE *f = fopen(fullPath, "rb");
  free(fullPath);
  if (f == nullptr)
    return nullptr;

  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  if (size < 0 || size > 100 * 1024 * 1024) {
    fclose(f);
    return nullptr;
  }
  fseek(f, 0, SEEK_SET);

  char *content = (char *)safeMalloc((size_t)size + 1);
  size_t bytesRead = fread(content, 1, (size_t)size, f);
  content[bytesRead] = '\0';
  fclose(f);
  return content;
}

static bool overlayWriteFileText(FileSystem *fs, const char *relativePath,
                                 const char *contents) {
  char *fullPath = resolveForWrite((OverlayFileSystem *)fs, relativePath);
  if (fullPath == nullptr)
    return false;
  ensureParentDir(fullPath);
  if (!breakHardlinkAlias(fullPath)) {
    free(fullPath);
    return false;
  }
  FILE *f = fopen(fullPath, "wb");
  free(fullPath);
  if (f == nullptr)
    return false;

  size_t len = strlen(contents);
  size_t written = fwrite(contents, 1, len, f);
  fclose(f);
  return written == len;
}

static bool overlayDeleteFile(FileSystem *fs, const char *relativePath) {
  char *fullPath = resolveForWrite((OverlayFileSystem *)fs, relativePath);
  if (fullPath == nullptr)
    return false;
  int result = remove(fullPath);
  free(fullPath);
  return result == 0;
}

static bool overlayRenameFile(FileSystem *fs, const char *oldRelativePath,
                              const char *newRelativePath) {
  char *oldFullPath = resolveForWrite((OverlayFileSystem *)fs, oldRelativePath);
  char *newFullPath = resolveForWrite((OverlayFileSystem *)fs, newRelativePath);
  if (oldFullPath == nullptr || newFullPath == nullptr) {
    free(oldFullPath);
    free(newFullPath);
    return false;
  }
  int result = rename(oldFullPath, newFullPath);
  free(oldFullPath);
  free(newFullPath);
  return result == 0;
}

static bool overlayReadFileBinary(FileSystem *fs, const char *relativePath,
                                  uint8_t **outData, int32_t *outSize) {
  char *fullPath = resolveForRead((OverlayFileSystem *)fs, relativePath);
  if (fullPath == nullptr)
    return false;
  FILE *f = fopen(fullPath, "rb");
  free(fullPath);
  if (f == nullptr)
    return false;

  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);

  uint8_t *data = (uint8_t *)safeMalloc((size_t)size);
  size_t bytesRead = fread(data, 1, (size_t)size, f);
  fclose(f);

  *outData = data;
  *outSize = (int32_t)bytesRead;
  return true;
}

static bool overlayWriteFileBinary(FileSystem *fs, const char *relativePath,
                                   const uint8_t *data, int32_t size) {
  char *fullPath = resolveForWrite((OverlayFileSystem *)fs, relativePath);
  if (fullPath == nullptr)
    return false;
  ensureParentDir(fullPath);
  if (!breakHardlinkAlias(fullPath)) {
    free(fullPath);
    return false;
  }
  FILE *f = fopen(fullPath, "wb");
  free(fullPath);
  if (f == nullptr)
    return false;

  size_t written = fwrite(data, 1, (size_t)size, f);
  fclose(f);
  return written == (size_t)size;
}

// ===[ Streaming Binary I/O ]===
// Handle wraps the FILE* plus the save-area write resolution for mutations

typedef struct {
  FILE *fp;
  // Save-area write resolution of the opened relative path, computed at open
  // time for every mode. binaryRewrite truncates content, which is a
  // mutation, so it must operate on this resolution and never on the path
  // backing the open FILE*: for a read-mode handle that backing may be
  // bundle-resident, and opening it "wb+" would destroy shipped content
  // outright. nullptr when the write resolution itself is refused (the
  // rewrite then becomes a loud no-op rather than a bundle mutation).
  char *writePath;
} OverlayBinaryHandle;

static OverlayBinaryHandle *overlayBinaryHandleNew(FILE *fp,
                                                   char *writePathTaken) {
  OverlayBinaryHandle *h =
      (OverlayBinaryHandle *)safeMalloc(sizeof(OverlayBinaryHandle));
  h->fp = fp;
  h->writePath = writePathTaken; // takes ownership
  return h;
}

static void *overlayBinaryOpen(FileSystem *fs, const char *relativePath,
                               int32_t mode) {
  OverlayFileSystem *ofs = (OverlayFileSystem *)fs;
  if (mode == GML_FILE_BIN_READ) {
    char *path = resolveForRead(ofs, relativePath);
    if (path == nullptr)
      return nullptr;
    FILE *f = fopen(path, "rb");
    free(path);
    if (f == nullptr)
      return nullptr;
    return overlayBinaryHandleNew(f, resolveForWrite(ofs, relativePath));
  }
  if (mode == GML_FILE_BIN_WRITE) {
    char *path = resolveForWrite(ofs, relativePath);
    if (path == nullptr)
      return nullptr;
    ensureParentDir(path);
    if (!breakHardlinkAlias(path)) {
      free(path);
      return nullptr;
    }
    FILE *f = fopen(path, "wb");
    if (f == nullptr) {
      free(path);
      return nullptr;
    }
    return overlayBinaryHandleNew(f, path); // ownership moves to the handle
  }
  // GML_FILE_BIN_READWRITE: preserve existing contents, but NEVER mutate
  // bundle content. The GameMaker filesystem sandbox forbids writing back to
  // the read-only bundle area (see the PS2 implementation's explicit rule),
  // so a file that resolves to a bundle-resident copy is shadowed
  // copy-on-write into the save area first: the game observes the bundle
  // bytes as the initial content, writes land in and persist inside the
  // save copy, and subsequent reads see the mutated save shadow through
  // ordinary save-first precedence.
  char *writePath = resolveForWrite(ofs, relativePath);
  if (writePath == nullptr)
    return nullptr;
  ensureParentDir(writePath);
  struct stat writeProbe;
  if (stat(writePath, &writeProbe) == 0) {
    // A save-resident copy already exists: open it in place - after
    // copy-breaking any hardlink alias, since in-place mutation of a shared
    // inode would rewrite whatever other namespace links it.
    if (!breakHardlinkAlias(writePath)) {
      free(writePath);
      return nullptr;
    }
    FILE *f = fopen(writePath, "r+b");
    if (f != nullptr)
      return overlayBinaryHandleNew(f, writePath); // ownership moves
    free(writePath);
    return nullptr;
  }
  char *readPath = resolveForRead(ofs, relativePath);
  if (readPath != nullptr && strcmp(readPath, writePath) != 0) {
    // The content exists only outside the save area (a bundle copy in
    // either mode, or a declared include in hermetic mode): shadow it into
    // the save area before handing out a writable handle.
    if (!copyFileBytesAtomic(readPath, writePath)) {
      free(readPath);
      free(writePath);
      return nullptr;
    }
  }
  free(readPath);
  FILE *f = fopen(writePath, "r+b");
  if (f == nullptr) {
    // No content anywhere yet: create the empty save-area file.
    f = fopen(writePath, "w+b");
  }
  if (f == nullptr) {
    free(writePath);
    return nullptr;
  }
  return overlayBinaryHandleNew(f, writePath); // ownership moves
}

static void overlayBinaryClose(MAYBE_UNUSED FileSystem *fs, void *handle) {
  if (handle == nullptr)
    return;
  OverlayBinaryHandle *h = (OverlayBinaryHandle *)handle;
  if (h->fp != nullptr)
    fclose(h->fp);
  free(h->writePath);
  free(h);
}

static int32_t overlayBinaryRead(MAYBE_UNUSED FileSystem *fs, void *handle,
                                 void *dst, int32_t n) {
  if (handle == nullptr || 0 >= n ||
      ((OverlayBinaryHandle *)handle)->fp == nullptr)
    return 0;
  return (int32_t)fread(dst, 1, (size_t)n, ((OverlayBinaryHandle *)handle)->fp);
}

static int32_t overlayBinaryWrite(MAYBE_UNUSED FileSystem *fs, void *handle,
                                  const void *src, int32_t n) {
  if (handle == nullptr || 0 >= n ||
      ((OverlayBinaryHandle *)handle)->fp == nullptr)
    return 0;
  return (int32_t)fwrite(src, 1, (size_t)n,
                         ((OverlayBinaryHandle *)handle)->fp);
}

static int32_t overlayBinaryTell(MAYBE_UNUSED FileSystem *fs, void *handle) {
  if (handle == nullptr || ((OverlayBinaryHandle *)handle)->fp == nullptr)
    return 0;
  return (int32_t)ftell(((OverlayBinaryHandle *)handle)->fp);
}

static bool overlayBinarySeek(MAYBE_UNUSED FileSystem *fs, void *handle,
                              int32_t pos) {
  if (handle == nullptr || ((OverlayBinaryHandle *)handle)->fp == nullptr)
    return false;
  return fseek(((OverlayBinaryHandle *)handle)->fp, pos, SEEK_SET) == 0;
}

static int32_t overlayBinarySize(MAYBE_UNUSED FileSystem *fs, void *handle) {
  if (handle == nullptr || ((OverlayBinaryHandle *)handle)->fp == nullptr)
    return 0;
  FILE *f = ((OverlayBinaryHandle *)handle)->fp;
  long saved = ftell(f);
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, saved, SEEK_SET);
  return (int32_t)size;
}

static void overlayBinaryRewrite(MAYBE_UNUSED FileSystem *fs, void *handle) {
  if (handle == nullptr)
    return;
  OverlayBinaryHandle *h = (OverlayBinaryHandle *)handle;
  if (h->fp != nullptr) {
    fclose(h->fp);
    h->fp = nullptr;
  }
  // Truncation is a mutation, so it operates on the save-area write
  // resolution captured at open time - never on the read backing, which for
  // a read-mode handle may be bundle-resident. Truncating means zero initial
  // content, so no copy-on-write shadow is needed; hardlink copy-breaking
  // still applies because "wb+" truncates an existing inode in place.
  if (h->writePath == nullptr)
    return;
  ensureParentDir(h->writePath);
  if (!breakHardlinkAlias(h->writePath))
    return;
  h->fp = fopen(h->writePath, "wb+");
}

static bool overlayDirectoryExists(FileSystem *fs, const char *relativePath) {
  char *fullPath = resolveForRead((OverlayFileSystem *)fs, relativePath);
  if (fullPath == nullptr)
    return false;
  struct stat st;
  bool exists = (stat(fullPath, &st) == 0 && S_ISDIR(st.st_mode));
  free(fullPath);
  return exists;
}

static bool overlayCreateDirectory(FileSystem *fs, const char *relativePath) {
  char *fullPath = resolveForWrite((OverlayFileSystem *)fs, relativePath);
  if (fullPath == nullptr)
    return false;
  int result = overlayMkdir(fullPath);
  free(fullPath);
  return result == 0;
}

static bool overlayDeleteDirectory(FileSystem *fs, const char *relativePath) {
  char *fullPath = resolveForWrite((OverlayFileSystem *)fs, relativePath);
  if (fullPath == nullptr)
    return false;
  int result = overlayRmdir(fullPath);
  free(fullPath);
  return result == 0;
}

// ===[ Directory Enumeration ]===

// Appends an entry, deduping by name.
static void dirListPush(FileSystemDirEntry **list, const char *name,
                        bool isDirectory) {
  repeat(arrlen(*list), i) {
    if (strcmp((*list)[i].name, name) == 0)
      return;
  }
  FileSystemDirEntry entry = {0};
  entry.name = safeStrdup(name);
  entry.isDirectory = isDirectory;
  arrput(*list, entry);
}

// Enumerates a single on-disk directory, appending its entries to the list.
// Missing directories are silently skipped.
static void listSingleDir(FileSystemDirEntry **list, const char *fullDir) {
#ifdef _WIN32
  // FindFirstFileA wants a "<dir>/*" search pattern.
  size_t dirLen = strlen(fullDir);
  char *search = (char *)safeMalloc(dirLen + 3);
  memcpy(search, fullDir, dirLen);
  search[dirLen] = '/';
  search[dirLen + 1] = '*';
  search[dirLen + 2] = '\0';
  WIN32_FIND_DATAA findData;
  HANDLE h = FindFirstFileA(search, &findData);
  free(search);
  if (h == INVALID_HANDLE_VALUE)
    return;
  do {
    const char *name = findData.cFileName;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
      continue;
    bool isDir = (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    dirListPush(list, name, isDir);
  } while (FindNextFileA(h, &findData));
  FindClose(h);
#else
  DIR *dir = opendir(fullDir);
  if (dir == nullptr)
    return;
  struct dirent *ent;
  while ((ent = readdir(dir)) != nullptr) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    // d_type may be DT_UNKNOWN on some filesystems, so stat to be sure.
    bool isDir = false;
    size_t dirLen = strlen(fullDir);
    size_t nameLen = strlen(ent->d_name);
    char *full = (char *)safeMalloc(dirLen + nameLen + 2);
    memcpy(full, fullDir, dirLen);
    full[dirLen] = '/';
    memcpy(full + dirLen + 1, ent->d_name, nameLen + 1);
    struct stat st;
    if (stat(full, &st) == 0)
      isDir = S_ISDIR(st.st_mode);
    free(full);
    dirListPush(list, ent->d_name, isDir);
  }
  closedir(dir);
#endif
}

static FileSystemDirEntry *overlayListDirectory(FileSystem *fs,
                                                const char *relativeDirPath) {
  OverlayFileSystem *ofs = (OverlayFileSystem *)fs;
  char *normalizedInput = normalizePath(relativeDirPath);
  FileSystemDirEntry *list = nullptr;
  if (isAbsolute(normalizedInput)) {
    listSingleDir(&list, normalizedInput);
    free(normalizedInput);
    return list;
  }
  // Canonicalize lexically: an escaping traversal (listDirectory("..") and
  // friends) yields the empty list rather than enumerating a parent root.
  char *normalized = canonicalizeRelativePath(normalizedInput);
  free(normalizedInput);
  if (normalized == nullptr)
    return nullptr;
  {
    // Save area first so it wins on dedupe, matching the read overlay (save
    // shadows bundle). A symlinked save-side directory is an escape attempt
    // and contributes nothing.
    char *saveFull = joinPath(ofs->savePath, normalized);
    if (!saveSideSymlinkEscape(ofs->savePath, saveFull))
      listSingleDir(&list, saveFull);
    free(saveFull);
    if (!ofs->hermeticSaveReads) {
      char *bundleFull = joinPath(ofs->bundlePath, normalized);
      listSingleDir(&list, bundleFull);
      free(bundleFull);
    } else {
      // Hermetic save-area reads: the bundle contributes only declared Included
      // Files whose parent directory is exactly the directory being listed.
      // Loose bundle entries stay invisible so mutable-state contaminants
      // cannot be observed through enumeration either.
      size_t dirLen = strlen(normalized);
      while (dirLen > 0 && normalized[dirLen - 1] == '/')
        dirLen--;
      repeat(shlen(ofs->bundleIncludeFiles), includeIndex) {
        const char *includePath = ofs->bundleIncludeFiles[includeIndex].key;
        const char *lastSlash = strrchr(includePath, '/');
        size_t includeDirLen =
            lastSlash != nullptr ? (size_t)(lastSlash - includePath) : 0;
        if (includeDirLen != dirLen)
          continue;
        if (dirLen > 0 && strncmp(includePath, normalized, dirLen) != 0)
          continue;
        const char *entryName =
            lastSlash != nullptr ? lastSlash + 1 : includePath;
        if (*entryName == '\0')
          continue;
        char *entryFull = joinPath(ofs->bundlePath, includePath);
        struct stat st;
        bool exists = stat(entryFull, &st) == 0;
        free(entryFull);
        if (exists)
          dirListPush(&list, entryName, S_ISDIR(st.st_mode));
      }
    }
  }
  free(normalized);
  return list;
}

// ===[ Vtable ]===

static FileSystemVtable overlayFileSystemVtable;

// ===[ Hermetic root separation validation ]===

// Lexically canonicalize an ABSOLUTE slash-separated path: empty and '.'
// components drop, '..' cancels the nearest preceding normal component, and
// traversal clamps at the filesystem root (an absolute path cannot escape
// upward, so a leading '..' simply drops). The result always begins with
// '/' and never carries a trailing slash except for the root itself.
static char *canonicalizeAbsoluteLexical(const char *absolute) {
  const char *body = absolute;
  while (*body == '/')
    body++;
  char *canonical = canonicalizeNormalize(body, nullptr);
  if (canonical == nullptr)
    return nullptr;
  // Clamp preserved leading '..' components at the filesystem root.
  const char *clamped = canonical;
  while (clamped[0] == '.' && clamped[1] == '.' &&
         (clamped[2] == '/' || clamped[2] == '\0'))
    clamped = clamped[2] == '/' ? clamped + 3 : clamped + 2;
  size_t len = strlen(clamped);
  char *out = (char *)safeMalloc(len + 2);
  out[0] = '/';
  memcpy(out + 1, clamped, len + 1);
  free(canonical);
  return out;
}


// Physical canonical form of a root path for hermetic root-separation
// validation: absolute, with the deepest EXISTING ancestor resolved through
// realpath (symlinks included) and the not-yet-existing tail re-appended
// and canonicalized lexically. Relative input resolves against the current
// working directory, matching how the overlay itself resolves it at use
// time. The save root commonly does not exist yet at configuration time, so
// the walk must tolerate missing tails; because those components do not
// exist they cannot be symlinks, and lexical canonicalization of the tail
// is exact for every constructible path. On Windows the containment model
// is already documented as lexical-only, so the form degrades to the
// lexical absolute canonicalization.
static char *physicalCanonicalForm(const char *verbatimPath) {
  char *normalized = normalizePath(verbatimPath);
  if (normalized == nullptr)
    return nullptr;
  char *absolute = nullptr;
  if (isAbsolute(normalized)) {
    absolute = safeStrdup(normalized);
  } else {
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd)) == nullptr) {
      free(normalized);
      return nullptr;
    }
    size_t need = strlen(cwd) + 1 + strlen(normalized) + 1;
    absolute = (char *)safeMalloc(need);
    snprintf(absolute, need, "%s/%s", cwd, normalized);
  }
  free(normalized);
#ifdef _WIN32
  char *lexicalOnly = canonicalizeAbsoluteLexical(absolute);
  free(absolute);
  return lexicalOnly;
#else
  // Walk probe down the absolute path until realpath succeeds. probe is
  // always a component-boundary prefix of absolute, so the suffix below it
  // is exactly the not-yet-existing tail.
  char *probe = safeStrdup(absolute);
  size_t probeLen = strlen(probe);
  while (probeLen > 1 && probe[probeLen - 1] == '/')
    probe[--probeLen] = '\0';
  char *base = nullptr;
  while (true) {
    base = realpath(probe, nullptr);
    if (base != nullptr)
      break;
    char *slash = strrchr(probe, '/');
    if (slash == nullptr || slash == probe) {
      base = safeStrdup("/");
      break;
    }
    *slash = '\0';
  }
  const char *tail = absolute + strlen(probe);
  while (*tail == '/')
    tail++;
  size_t need = strlen(base) + 1 + strlen(tail) + 1;
  char *composite = (char *)safeMalloc(need);
  if (strcmp(base, "/") == 0)
    snprintf(composite, need, "/%s", tail);
  else
    snprintf(composite, need, "%s/%s", base, tail);
  free(base);
  free(probe);
  char *canonical = canonicalizeAbsoluteLexical(composite);
  free(composite);
  free(absolute);
  return canonical;
#endif
}


// ===[ Vnode-aware physical root identity ]===

// realpath output is NOT a physical identity key on macOS: firmlinks (the
// /Users <-> /System/Volumes/Data/Users data-volume aliasing) are transparent
// VFS mappings, not symlinks, so the same directory canonicalizes to
// different strings depending on which namespace spelling was used
// (rereview5 R6-F0). Physical identity is the vnode: the (st_dev, st_ino)
// pair of the deepest existing ancestor, plus the canonical lexical tail of
// not-yet-existing components below it. The directory tree itself is single
// regardless of aliasing, so containment reduces to comparing the save
// root's anchor position against the bundle root's anchor chain - stat()
// resolves whatever aliasing each level carries, making firmlink aliases
// impossible to hide behind by construction.

#define OVERLAP_DISJOINT 0
#define OVERLAP_EXACT 1
#define OVERLAP_BUNDLE_INSIDE_SAVE 2
#define OVERLAP_UNCOMPUTABLE -1

#ifndef _WIN32
typedef struct {
  bool valid;
  dev_t dev;
  ino_t ino;
  // Canonical relative path from the anchor vnode down to the root itself:
  // components of a canonical absolute path, so never any traversal.
  char tail[2048];
} VnodeAnchor;

// Anchor of a canonical absolute path (the physicalCanonicalForm output:
// absolute, symlink-free, free of traversal components): the vnode of its
// deepest existing ancestor plus the lexical tail below it.
static VnodeAnchor vnodeAnchorOf(const char *canonicalAbsolute) {
  VnodeAnchor out;
  out.valid = false;
  out.tail[0] = '\0';
  char probe[4096];
  snprintf(probe, sizeof(probe), "%s", canonicalAbsolute);
  size_t probeLen = strlen(probe);
  while (probeLen > 1 && probe[probeLen - 1] == '/')
    probe[--probeLen] = '\0';
  while (true) {
    struct stat st;
    if (stat(probe, &st) == 0) {
      out.dev = st.st_dev;
      out.ino = st.st_ino;
      out.valid = true;
      break;
    }
    char *slash = strrchr(probe, '/');
    if (slash == nullptr || slash == probe) {
      // The filesystem root always stats; reaching here means even it
      // failed, which is not a viable host for anything.
      return out;
    }
    *slash = '\0';
  }
  // probe is always a component-boundary byte prefix of the input, so the
  // tail is exactly the suffix below it.
  const char *tail = canonicalAbsolute + strlen(probe);
  while (*tail == '/')
    tail++;
  snprintf(out.tail, sizeof(out.tail), "%s", tail);
  return out;
}


// True when canonical relative path `parent` equals `child` or is a proper
// component-boundary prefix of it. Both are traversal-free canonical forms.
// The empty parent (the anchor vnode itself) is the universal parent.
static int canonicalTailRelation(const char *parentTail, const char *childTail) {
  if (strcmp(parentTail, childTail) == 0)
    return OVERLAP_EXACT;
  size_t len = strlen(parentTail);
  if (len == 0)
    return OVERLAP_BUNDLE_INSIDE_SAVE;
  if (strncmp(childTail, parentTail, len) == 0 && childTail[len] == '/')
    return OVERLAP_BUNDLE_INSIDE_SAVE;
  return OVERLAP_DISJOINT;
}
#endif // _WIN32


// Physical relationship of the bundle root to the save root, computed from
// their canonical absolute forms. POSIX compares vnodes: the save root's
// anchor position (vnode + tail) against every position in the bundle
// root's ancestry chain, so exact overlap and containment are detected
// through symlinks, firmlinks and any other aliasing the platform VFS
// resolves through stat. Windows has no portable inode identity in this
// codebase and already documents lexical-only containment, so it degrades
// to the lexical comparison.
//
// Two honesty limits of this proof, neither a live operational bypass for a
// bootable bundle tree. First, validation is a point-in-time property of
// pathnames: it proves the roots are physically separable AT CONFIGURATION
// TIME, while later rearrangement of the tree (renames, replaced
// components, mount changes) can invalidate the separation because
// resolution continues through the stored path strings rather than pinned
// directory file descriptors. Second, the not-yet-existing tail below the
// anchor vnode is compared lexically, not by filesystem-equivalence rules:
// on case-insensitive or normalization-insensitive volumes a purely
// predictive configuration - both sides of the would-be overlap absent at
// validation time - can miss a collision between tail spellings that the
// volume would later fold into one object. For a bootable game the bundle
// root already exists, so any save prefix physically containing it resolves
// through the existing directory and anchors there regardless of case or
// normalization spelling; the missed shape requires both sides absent and
// is a future-creation invalidation, not a live alias.
static int physicalOverlapRelation(const char *saveCanonical,
                                   const char *bundleCanonical) {
#ifdef _WIN32
  if (strcmp(saveCanonical, bundleCanonical) == 0)
    return OVERLAP_EXACT;
  size_t saveLen = strlen(saveCanonical);
  if (strcmp(saveCanonical, "/") == 0)
    return OVERLAP_BUNDLE_INSIDE_SAVE;
  if (strncmp(bundleCanonical, saveCanonical, saveLen) == 0 &&
      bundleCanonical[saveLen] == '/')
    return OVERLAP_BUNDLE_INSIDE_SAVE;
  return OVERLAP_DISJOINT;
#else
  VnodeAnchor saveAnchor = vnodeAnchorOf(saveCanonical);
  if (!saveAnchor.valid)
    return OVERLAP_UNCOMPUTABLE;
  // Walk the bundle root's ancestry from its deepest spelling upward. probe
  // is always a component-boundary byte prefix of bundleCanonical, so the
  // path from a probe position down to the bundle root is exactly the
  // suffix below it - canonical and traversal-free.
  char probe[4096];
  snprintf(probe, sizeof(probe), "%s", bundleCanonical);
  size_t probeLen = strlen(probe);
  while (probeLen > 1 && probe[probeLen - 1] == '/')
    probe[--probeLen] = '\0';
  while (true) {
    struct stat st;
    if (stat(probe, &st) == 0 && st.st_dev == saveAnchor.dev &&
        st.st_ino == saveAnchor.ino) {
      const char *suffix = bundleCanonical + strlen(probe);
      while (*suffix == '/')
        suffix++;
      return canonicalTailRelation(saveAnchor.tail, suffix);
    }
    char *slash = strrchr(probe, '/');
    if (slash == nullptr || slash == probe) {
      // Final position: the filesystem root itself.
      struct stat rootSt;
      if (stat("/", &rootSt) == 0 && rootSt.st_dev == saveAnchor.dev &&
          rootSt.st_ino == saveAnchor.ino) {
        const char *suffix = bundleCanonical;
        while (*suffix == '/')
          suffix++;
        return canonicalTailRelation(saveAnchor.tail, suffix);
      }
      return OVERLAP_DISJOINT;
    }
    *slash = '\0';
  }
#endif
}


// ===[ Lifecycle ]===

// Returns a heap-allocated copy of `path` guaranteed to end with '/'. Empty
// input becomes "./".
static char *withTrailingSlash(const char *path) {
  if (path == nullptr || path[0] == '\0')
    return safeStrdup("./");
  size_t len = strlen(path);
  char last = path[len - 1];
  if (last == '/' || last == '\\') {
    char *out = safeStrdup(path);
    if (last == '\\')
      out[len - 1] = '/';
    return out;
  }
  char *out = (char *)safeMalloc(len + 2);
  memcpy(out, path, len);
  out[len] = '/';
  out[len + 1] = '\0';
  return out;
}

OverlayFileSystem *OverlayFileSystem_create(const char *bundlePath,
                                            const char *savePath) {
  OverlayFileSystem *fs =
      (OverlayFileSystem *)safeCalloc(1, sizeof(OverlayFileSystem));
  fs->base.vtable = &overlayFileSystemVtable;
  overlayFileSystemVtable.resolvePath = overlayResolvePath;
  overlayFileSystemVtable.fileExists = overlayFileExists;
  overlayFileSystemVtable.readFileText = overlayReadFileText;
  overlayFileSystemVtable.writeFileText = overlayWriteFileText;
  overlayFileSystemVtable.deleteFile = overlayDeleteFile;
  overlayFileSystemVtable.renameFile = overlayRenameFile;
  overlayFileSystemVtable.readFileBinary = overlayReadFileBinary;
  overlayFileSystemVtable.writeFileBinary = overlayWriteFileBinary;
  overlayFileSystemVtable.binaryOpen = overlayBinaryOpen;
  overlayFileSystemVtable.binaryClose = overlayBinaryClose;
  overlayFileSystemVtable.binaryRead = overlayBinaryRead;
  overlayFileSystemVtable.binaryWrite = overlayBinaryWrite;
  overlayFileSystemVtable.binaryTell = overlayBinaryTell;
  overlayFileSystemVtable.binarySeek = overlayBinarySeek;
  overlayFileSystemVtable.binarySize = overlayBinarySize;
  overlayFileSystemVtable.binaryRewrite = overlayBinaryRewrite;
  overlayFileSystemVtable.directoryExists = overlayDirectoryExists;
  overlayFileSystemVtable.createDirectory = overlayCreateDirectory;
  overlayFileSystemVtable.deleteDirectory = overlayDeleteDirectory;
  overlayFileSystemVtable.listDirectory = overlayListDirectory;
  fs->bundlePath = withTrailingSlash(bundlePath);
  fs->savePath = withTrailingSlash(savePath);
  fs->bundleCanonicalRoot = canonicalRootKey(fs->bundlePath);
  fs->saveCanonicalRoot = canonicalRootKey(fs->savePath);
  // stb_ds shput does not copy string keys; only strdup-mode tables do.
  // Both hermetic tables are keyed by short-lived normalized path buffers,
  // so they must own their keys. strdup-mode tables free their keys in
  // shfree, keeping OverlayFileSystem_destroy sufficient.
  sh_new_strdup(fs->bundleIncludeFiles);
  sh_new_strdup(fs->hermeticWarnedPaths);
  return fs;
}

bool OverlayFileSystem_configureHermeticSaveReads(OverlayFileSystem *fs,
                                                  char **includeFiles,
                                                  int includeFileCount) {
  if (fs == nullptr)
    return false;
  // Hermetic mode is sound only when the save and bundle security roles are
  // physically separable (rereview4 R5-F0). Exact overlap makes every bundle
  // file readable/writable/deletable as save content, and a bundle root
  // physically CONTAINED IN the save root exposes undeclared bundle content
  // through both already-resolved and logical save-relative spellings while
  // write-like operations can mutate or delete shipped files. The inverse
  // direction - a save root inside the bundle - is sound because save-first
  // precedence shadows the bundle spelling and write containment still
  // applies, so it stays supported. Comparison is physical, not lexical:
  // realpath-resolved for existing components so symlinked or aliased
  // spellings of the same directory cannot masquerade as separate roots.
  char *physBundle = physicalCanonicalForm(fs->bundlePath);
  char *physSave = physicalCanonicalForm(fs->savePath);
  int relation = OVERLAP_UNCOMPUTABLE;
  if (physBundle != nullptr && physSave != nullptr)
    relation = physicalOverlapRelation(physSave, physBundle);
  // The comparison failing to compute at all (cwd unreadable, allocation
  // failure, unstat-able anchor) fails closed rather than enabling an
  // unverifiable boundary.
  bool exactOverlap = relation != OVERLAP_DISJOINT &&
                      relation != OVERLAP_BUNDLE_INSIDE_SAVE;
  bool bundleInsideSave = relation == OVERLAP_BUNDLE_INSIDE_SAVE;
  if (exactOverlap || bundleInsideSave) {
    logError("hermetic save-area reads refuse overlapping roots: the save "
             "folder '%s' %s the bundle directory '%s'\n"
             "  physical save:   %s\n"
             "  physical bundle: %s\n"
             "Exact overlap or a bundle directory inside the save area makes "
             "the read-only bundle boundary meaningless: every shipped file "
             "becomes readable, writable and deletable as save content. "
             "Choose a save folder OUTSIDE the bundle directory, for example "
             "a sibling 'save' folder next to it.\n",
             fs->savePath,
             bundleInsideSave ? "physically contains"
                              : "is identical to (or indistinguishable from)",
             fs->bundlePath, physSave != nullptr ? physSave : "<unresolved>",
             physBundle != nullptr ? physBundle : "<unresolved>");
    free(physBundle);
    free(physSave);
    return false;
  }
  free(physBundle);
  free(physSave);
  fs->hermeticSaveReads = true;
  repeat(includeFileCount, includeIndex) {
    const char *raw = includeFiles[includeIndex];
    if (raw == nullptr || *raw == '\0')
      continue;
    char *normalized = normalizePath(raw);
    // Absolute paths bypass the overlay entirely, so declaring one would be
    // dead configuration; skip it loudly rather than misreading intent.
    if (isAbsolute(normalized)) {
      logWarn("--bundle-include-file entry '%s' is absolute and can never be a "
              "bundle-relative read; ignoring it\n",
              raw);
      free(normalized);
      continue;
    }
    // Declarations share the read-side canonical form: nested subpaths are a
    // deliberate, legitimate part of the include grammar (GameMaker Included
    // Files can carry directory structure), but a declaration that escapes
    // its root through traversal can never name bundle content and is
    // rejected loudly rather than smuggling containment violations into the
    // positive list.
    char *canonical = canonicalizeRelativePath(normalized);
    free(normalized);
    if (canonical == nullptr) {
      logWarn("--bundle-include-file entry '%s' escapes the bundle root "
              "through traversal; refusing the declaration\n",
              raw);
      continue;
    }
    if (*canonical == '\0') {
      logWarn("--bundle-include-file entry '%s' canonicalizes to the bundle "
              "root itself; refusing the declaration\n",
              raw);
      free(canonical);
      continue;
    }
    if (shgeti(fs->bundleIncludeFiles, canonical) < 0)
      shput(fs->bundleIncludeFiles, canonical, true);
    free(canonical);
  }
  return true;
}

void OverlayFileSystem_destroy(OverlayFileSystem *fs) {
  if (fs == nullptr)
    return;
  shfree(fs->bundleIncludeFiles);
  shfree(fs->hermeticWarnedPaths);
  free(fs->bundlePath);
  free(fs->savePath);
  free(fs->bundleCanonicalRoot);
  free(fs->saveCanonicalRoot);
  free(fs);
}
