#include "cli/path_utils.h"

#include <stdio.h>
#include <string.h>

#ifndef _WIN32
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fputc('\n', stderr);                                                     \
      return false;                                                            \
    }                                                                          \
  } while (0)

static bool write_file(const char *path) {
  FILE *file = fopen(path, "wb");
  if (file == NULL)
    return false;
  fputs("x", file);
  return fclose(file) == 0;
}

static bool test_same_file_paths(void) {
  char dirTemplate[] = "/tmp/vssnap-path-utils-XXXXXX";
  char *dir = mkdtemp(dirTemplate);
  CHECK(dir != NULL, "mkdtemp failed");

  char input[4096];
  char inputDot[4096];
  char inputHardlink[4096];
  char sibling[4096];
  char missing[4096];
  snprintf(input, sizeof(input), "%s/input.graph", dir);
  snprintf(inputDot, sizeof(inputDot), "%s/./input.graph", dir);
  snprintf(inputHardlink, sizeof(inputHardlink), "%s/input-hardlink.graph",
           dir);
  snprintf(sibling, sizeof(sibling), "%s/sibling.graph", dir);
  snprintf(missing, sizeof(missing), "%s/missing.graph", dir);

  CHECK(write_file(input), "failed to create input fixture");
  CHECK(write_file(sibling), "failed to create sibling fixture");
  CHECK(link(input, inputHardlink) == 0, "failed to create hardlink fixture");

  CHECK(paths_refer_to_same_file(input, input),
        "identical input/output path was not detected");
  CHECK(paths_refer_to_same_file(input, inputDot),
        "dot-normalized input/output path was not detected");
  CHECK(paths_refer_to_same_file(input, inputHardlink),
        "hard-linked input/output path was not detected");
  CHECK(!paths_refer_to_same_file(input, sibling),
        "distinct sibling files were treated as identical");
  CHECK(!paths_refer_to_same_file(input, missing),
        "missing sibling output was treated as input");
  CHECK(!paths_refer_to_same_file(NULL, input),
        "NULL input was not conservative-false");
  CHECK(!paths_refer_to_same_file(input, NULL),
        "NULL output was not conservative-false");

  unlink(inputHardlink);
  unlink(sibling);
  unlink(input);
  rmdir(dir);
  return true;
}
#else
static bool test_same_file_paths(void) {
  fprintf(stderr, "skip - POSIX filesystem fixture unavailable on Windows\n");
  return true;
}
#endif

int main(void) {
  if (!test_same_file_paths())
    return 1;
  puts("PASS test_paths_refer_to_same_file");
  return 0;
}
