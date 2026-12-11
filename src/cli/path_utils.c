#include "path_utils.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <stdlib.h>

static void normalize_windows_path(char *path) {
  for (char *c = path; *c != '\0'; c++) {
    if (*c == '\\')
      *c = '/';
    if (*c >= 'A' && *c <= 'Z')
      *c = (char)(*c - 'A' + 'a');
  }
}

bool paths_refer_to_same_file(const char *inputPath, const char *outputPath) {
  if (inputPath == NULL || outputPath == NULL)
    return false;
  char inputFull[_MAX_PATH];
  char outputFull[_MAX_PATH];
  if (_fullpath(inputFull, inputPath, sizeof(inputFull)) == NULL)
    return false;
  if (_fullpath(outputFull, outputPath, sizeof(outputFull)) == NULL)
    return false;
  normalize_windows_path(inputFull);
  normalize_windows_path(outputFull);
  return strcmp(inputFull, outputFull) == 0;
}
#else
#include <libgen.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

bool paths_refer_to_same_file(const char *inputPath, const char *outputPath) {
  struct stat inputStat;
  struct stat outputStat;
  if (inputPath == NULL || outputPath == NULL)
    return false;
  if (stat(inputPath, &inputStat) != 0)
    return false;
  if (stat(outputPath, &outputStat) == 0) {
    return inputStat.st_dev == outputStat.st_dev &&
           inputStat.st_ino == outputStat.st_ino;
  }

  char inputReal[PATH_MAX];
  if (realpath(inputPath, inputReal) == NULL)
    return false;
  if (strlen(outputPath) >= PATH_MAX)
    return false;

  char outputDirCopy[PATH_MAX];
  char outputBaseCopy[PATH_MAX];
  strcpy(outputDirCopy, outputPath);
  strcpy(outputBaseCopy, outputPath);
  const char *outputDir = dirname(outputDirCopy);
  const char *outputBase = basename(outputBaseCopy);
  if (outputDir == NULL || outputBase == NULL || outputBase[0] == '\0' ||
      strcmp(outputBase, ".") == 0 || strcmp(outputBase, "..") == 0) {
    return false;
  }

  char outputDirReal[PATH_MAX];
  if (realpath(outputDir, outputDirReal) == NULL)
    return false;
  char outputReal[PATH_MAX];
  size_t outputDirRealLength = strlen(outputDirReal);
  const char *separator =
      outputDirRealLength > 0 && outputDirReal[outputDirRealLength - 1] == '/'
          ? ""
          : "/";
  int outputRealLength = snprintf(outputReal, sizeof(outputReal), "%s%s%s",
                                  outputDirReal, separator, outputBase);
  if (outputRealLength < 0 || (size_t)outputRealLength >= sizeof(outputReal))
    return false;
  return strcmp(inputReal, outputReal) == 0;
}
#endif
