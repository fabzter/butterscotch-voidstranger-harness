#ifndef _BS_CLI_PATH_UTILS_H_
#define _BS_CLI_PATH_UTILS_H_

#include <stdbool.h>

/* Conservative same-file test for an existing input path and an output path
 * that may not exist yet. POSIX uses dev/ino identity for existing outputs and
 * canonicalizes the output parent for ENOENT outputs; false can therefore mean
 * "different", "unknown", or an invalid/inaccessible input, but never relies on
 * a plain spelling comparison. */
bool paths_refer_to_same_file(const char *inputPath, const char *outputPath);

#endif /* _BS_CLI_PATH_UTILS_H_ */
