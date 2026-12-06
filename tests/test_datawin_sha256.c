// Focused integration assertion for DataWinParserOptions.computeSha256.
//
// The expected digest below is external evidence for the committed donor
// fixture (shasum -a 256 tests/loritta-and-the-stars/data.win), not a digest
// produced by the parser path under test. The 271,866-byte fixture is large
// enough to exercise multiple 128 KiB streaming reads in the default
// per-chunk path. The test exercises all three donor load types because each
// has a different hash input path: streaming FILE* reads, preloaded memory,
// and mapped memory.

#include "data_win.h"
#include "log.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DATAWIN_SHA256_FIXTURE
#error "DATAWIN_SHA256_FIXTURE must be defined by CMake"
#endif

// shasum -a 256 tests/loritta-and-the-stars/data.win
#define EXPECTED_FIXTURE_SHA256_HEX "5112f802c12ac66689bb61095db66c102f143ce7af235ad2d60ad7e02d504b13"

static int failures = 0;

void platformLog(const logType type, const char* format, va_list va) {
    (void)type;
    vfprintf(stderr, format, va);
}

#define CHECK_TRUE(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message); \
            failures++; \
        } \
    } while (0)

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool decode_sha256_hex(const char* hex, uint8_t out[32]) {
    if (!hex || strlen(hex) != 64) return false;
    for (unsigned i = 0; i < 32; i++) {
        int hi = hex_value(hex[i * 2]);
        int lo = hex_value(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static void hex_encode(const uint8_t* bytes, size_t len, char* out) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hex[bytes[i] >> 4];
        out[i * 2 + 1] = hex[bytes[i] & 15];
    }
    out[len * 2] = '\0';
}

static void enable_full_parse(DataWinParserOptions* options) {
    memset(options, 0, sizeof(*options));
    options->parseGen8 = true;
    options->parseOptn = true;
    options->parseLang = true;
    options->parseExtn = true;
    options->parseSond = true;
    options->parseAgrp = true;
    options->parseSprt = true;
    options->parseBgnd = true;
    options->parsePath = true;
    options->parseScpt = true;
    options->parseGlob = true;
    options->parseShdr = true;
    options->parseFont = true;
    options->parseTmln = true;
    options->parseObjt = true;
    options->parseRoom = true;
    options->parseTpag = true;
    options->parseCode = true;
    options->parseVari = true;
    options->parseFunc = true;
    options->parseStrg = true;
    options->parseTxtr = true;
    options->parseAudo = true;
    options->skipLoadingPreciseMasksForNonPreciseSprites = true;
    options->computeSha256 = true;
}

static void check_load_type(DataWinLoadType loadType, const char* caseName, const uint8_t expected[32]) {
    DataWinParserOptions options;
    enable_full_parse(&options);
    options.loadType = loadType;

    DataWin* dw = DataWin_parse(DATAWIN_SHA256_FIXTURE, options);
    if (!dw) {
        fprintf(stderr, "FAIL %s: DataWin_parse returned NULL\n", caseName);
        failures++;
        return;
    }

    CHECK_TRUE(dw->hasSha256, "DataWin has SHA-256 when computeSha256 is enabled");
    if (memcmp(dw->sha256, expected, 32) != 0) {
        char actualHex[65];
        char expectedHex[65];
        hex_encode(dw->sha256, 32, actualHex);
        hex_encode(expected, 32, expectedHex);
        fprintf(stderr, "FAIL %s: DataWin.sha256 %s, expected external donor digest %s\n",
                caseName, actualHex, expectedHex);
        failures++;
    }

    DataWin_free(dw);
}

int main(void) {
    uint8_t expected[32];
    CHECK_TRUE(decode_sha256_hex(EXPECTED_FIXTURE_SHA256_HEX, expected), "external fixture digest decodes");

    check_load_type(DATAWINLOADTYPE_LOAD_PER_CHUNK, "LOAD_PER_CHUNK", expected);
    check_load_type(DATAWINLOADTYPE_LOAD_IN_MEMORY_AHEAD_OF_TIME, "LOAD_IN_MEMORY_AHEAD_OF_TIME", expected);
    check_load_type(DATAWINLOADTYPE_MAP_FILE, "MAP_FILE", expected);

    if (failures != 0) {
        fprintf(stderr, "test_datawin_sha256: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_datawin_sha256: PASS\n");
    return 0;
}
