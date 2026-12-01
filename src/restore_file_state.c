#include "restore_file_state.h"

#include "ini.h"
#include "stb_ds.h"

void Runner_invalidateExternalFileState(Runner* runner) {
    if (runner == nullptr) return;

    // INI state is a byte-level cache of the pre-restore tree in both forms:
    // the currently open document and the last-closed fast-reopen document.
    // Neither may survive the atomic sandbox exchange. Discard rather than
    // close: flushing a dirty replay-lineage document here would write into
    // the newly restored endpoint tree and destroy the lineage the parent just
    // installed.
    if (runner->currentIni != nullptr) {
        Ini_free(runner->currentIni);
        runner->currentIni = nullptr;
    }
    free(runner->currentIniPath);
    runner->currentIniPath = nullptr;
    runner->currentIniDirty = false;

    if (runner->cachedIni != nullptr) {
        Ini_free(runner->cachedIni);
        runner->cachedIni = nullptr;
    }
    free(runner->cachedIniPath);
    runner->cachedIniPath = nullptr;

    // Text reads snapshot the whole file at open time and text writes buffer
    // until close. Both forms are bound to the superseded tree. Void Stranger
    // does not hold these handles across frame boundaries; if an unusual game
    // does, failing the stale handle closed is safer than letting it observe
    // or flush bytes from the wrong lineage.
    repeat(MAX_OPEN_TEXT_FILES, i) {
        OpenTextFile* file = &runner->openTextFiles[i];
        if (!file->isOpen) continue;
        free(file->content);
        free(file->writeBuffer);
        free(file->filePath);
        ZERO_STRUCT(*file);
    }

    // Binary handles refer to host file descriptors/inodes from before the
    // atomic exchange. Close them without interpreting pending data; binary
    // writes in this engine are already streamed through the FileSystem vtable
    // rather than buffered in OpenBinaryFile.
    repeat(MAX_OPEN_BINARY_FILES, i) {
        OpenBinaryFile* file = &runner->openBinaryFiles[i];
        if (!file->isOpen) continue;
        if (runner->fileSystem != nullptr && runner->fileSystem->vtable != nullptr &&
            runner->fileSystem->vtable->binaryClose != nullptr && file->handle != nullptr) {
            runner->fileSystem->vtable->binaryClose(runner->fileSystem, file->handle);
        }
        ZERO_STRUCT(*file);
    }

    // file_find_* snapshots a directory listing. Drop it so the first
    // interactive enumeration is derived from the restored tree.
    repeat(arrlen(runner->fileFindResults), i) {
        free(runner->fileFindResults[i]);
    }
    arrfree(runner->fileFindResults);
    runner->fileFindResults = nullptr;
    runner->fileFindPosition = 0;
}
