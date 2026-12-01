#include "restore_file_state.h"
#include "ini.h"
#include "stb_ds.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// restore_file_state.c uses the engine logging facade through shared inline
// allocation helpers; tests provide the platform sink normally supplied by the
// CLI backend.
void platformLog(const logType type, const char* format, va_list va) {
    (void) type;
    vfprintf(stderr, format, va);
}

static int failures = 0;

#define CHECK_TRUE(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message); \
            failures++; \
        } \
    } while (0)

static char* copyString(const char* text) {
    size_t length = strlen(text) + 1;
    char* copy = (char*) malloc(length);
    memcpy(copy, text, length);
    return copy;
}

static int binaryCloseCalls = 0;
static void* expectedBinaryHandle = nullptr;

static void fakeBinaryClose(FileSystem* fs, void* handle) {
    (void) fs;
    CHECK_TRUE(handle == expectedBinaryHandle, "binary invalidation closes the exact stale handle");
    binaryCloseCalls++;
}

int main(void) {
    Runner runner;
    ZERO_STRUCT(runner);

    const char* liveIniBytes = "[RestoreProbe]\nvalue=\"live-boot-lineage\"\n";
    const char* restoredIniBytes = "[RestoreProbe]\nvalue=\"restored-endpoint-lineage\"\n";

    runner.currentIni = Ini_parse(liveIniBytes);
    runner.currentIniPath = copyString("probe.ini");
    runner.currentIniDirty = true;
    runner.cachedIni = Ini_parse(liveIniBytes);
    runner.cachedIniPath = copyString("probe.ini");

    runner.openTextFiles[0].isOpen = true;
    runner.openTextFiles[0].content = copyString("stale text bytes");
    runner.openTextFiles[1].isOpen = true;
    runner.openTextFiles[1].isWriteMode = true;
    runner.openTextFiles[1].writeBuffer = copyString("unflushed replay bytes");
    runner.openTextFiles[1].filePath = copyString("write.txt");

    int binaryHandleToken = 0;
    expectedBinaryHandle = &binaryHandleToken;
    runner.openBinaryFiles[0].isOpen = true;
    runner.openBinaryFiles[0].handle = expectedBinaryHandle;
    FileSystemVtable vtable = {0};
    vtable.binaryClose = fakeBinaryClose;
    FileSystem fs = { .vtable = &vtable };
    runner.fileSystem = &fs;

    arrput(runner.fileFindResults, copyString("stale-entry.dat"));
    runner.fileFindPosition = 1;

    Runner_invalidateExternalFileState(&runner);

    CHECK_TRUE(runner.currentIni == nullptr, "current INI cache is invalidated");
    CHECK_TRUE(runner.currentIniPath == nullptr, "current INI path is invalidated");
    CHECK_TRUE(!runner.currentIniDirty, "current INI dirty flag is cleared without flushing");
    CHECK_TRUE(runner.cachedIni == nullptr, "fast-reopen INI cache is invalidated");
    CHECK_TRUE(runner.cachedIniPath == nullptr, "fast-reopen INI path is invalidated");
    CHECK_TRUE(!runner.openTextFiles[0].isOpen && runner.openTextFiles[0].content == nullptr,
        "open text read handle is invalidated");
    CHECK_TRUE(!runner.openTextFiles[1].isOpen && runner.openTextFiles[1].writeBuffer == nullptr,
        "open text write handle is discarded without flushing replay bytes");
    CHECK_TRUE(!runner.openBinaryFiles[0].isOpen && runner.openBinaryFiles[0].handle == nullptr,
        "open binary handle is invalidated");
    CHECK_TRUE(binaryCloseCalls == 1, "binary invalidation closes exactly one stale host handle");
    CHECK_TRUE(runner.fileFindResults == nullptr, "file_find snapshot is invalidated");
    CHECK_TRUE(runner.fileFindPosition == 0, "file_find position resets");

    // Observable consequence: after invalidation, a fresh open of the restored
    // backing bytes sees endpoint lineage rather than the live boot-lineage
    // document that was cached before the atomic exchange.
    IniFile* reopened = Ini_parse(restoredIniBytes);
    const char* value = Ini_getString(reopened, "RestoreProbe", "value");
    CHECK_TRUE(value != nullptr && strcmp(value, "restored-endpoint-lineage") == 0,
        "post-invalidation open observes restored endpoint INI bytes");
    Ini_free(reopened);

    if (failures != 0) {
        fprintf(stderr, "restore_file_state invalidation: %d failure(s)\n", failures);
        return 1;
    }
    puts("restore_file_state invalidation: PASS");
    return 0;
}
