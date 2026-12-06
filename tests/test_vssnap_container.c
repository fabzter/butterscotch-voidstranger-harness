#include "snapshot/vssnap.h"
#include "snapshot/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

static int failures = 0;

#define CHECK_TRUE(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message); \
            failures++; \
        } \
    } while (0)

#define CHECK_EQ_U32(actual, expected, message) \
    do { \
        uint32_t a_ = (uint32_t)(actual); \
        uint32_t e_ = (uint32_t)(expected); \
        if (a_ != e_) { \
            fprintf(stderr, "FAIL %s:%d: %s (got %u, expected %u)\n", __FILE__, __LINE__, message, a_, e_); \
            failures++; \
        } \
    } while (0)

#define CHECK_EQ_U64(actual, expected, message) \
    do { \
        uint64_t a_ = (uint64_t)(actual); \
        uint64_t e_ = (uint64_t)(expected); \
        if (a_ != e_) { \
            fprintf(stderr, "FAIL %s:%d: %s (got %llu, expected %llu)\n", __FILE__, __LINE__, message, \
                    (unsigned long long)a_, (unsigned long long)e_); \
            failures++; \
        } \
    } while (0)

static void hex_encode(const uint8_t* bytes, size_t len, char* out) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hex[bytes[i] >> 4];
        out[i * 2 + 1] = hex[bytes[i] & 15];
    }
    out[len * 2] = '\0';
}

static uint32_t read_u32le_at(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_u64le_at(const uint8_t* p) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++) v |= ((uint64_t)p[i]) << (i * 8);
    return v;
}

static void write_u32le_at(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void write_u64le_at(uint8_t* p, uint64_t v) {
    for (unsigned i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (i * 8));
}

static uint8_t* read_file(const char* path, size_t* outLen) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t* bytes = (uint8_t*)malloc((size_t)n + 1);
    if (!bytes) { fclose(f); return NULL; }
    if ((size_t)n != 0 && fread(bytes, 1, (size_t)n, f) != (size_t)n) {
        free(bytes);
        fclose(f);
        return NULL;
    }
    fclose(f);
    bytes[n] = 0;
    *outLen = (size_t)n;
    return bytes;
}

static bool write_file(const char* path, const uint8_t* bytes, size_t len) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(bytes, 1, len, f) == len;
    if (fclose(f) != 0) ok = false;
    return ok;
}

static void fixture_meta(VssnapMeta* meta) {
    memset(meta, 0, sizeof(*meta));
    meta->schemaMajor = VSSNAP_SCHEMA_MAJOR;
    meta->schemaMinor = VSSNAP_SCHEMA_MINOR;
    meta->realWidth = 8;
    meta->captureFrame = 996;
    meta->semanticFeatureFlags = UINT64_C(0x100000001);
    for (unsigned i = 0; i < 32; i++) meta->donorSha256[i] = (uint8_t)(0xA0 + i);
    strcpy(meta->engineCommit, "fixture-engine-commit");
    strcpy(meta->wadVersion, "fixture-wad-17");
    strcpy(meta->captureLane, "fixture-lane");
    strcpy(meta->metaVisibility, "invisible");
    strcpy(meta->artifactProvenance, "fixture-provenance");
}

static void make_time_payload(uint8_t* out, size_t len) {
    static const char pattern[] = "logical-time/rng/fixture-padding:";
    size_t plen = strlen(pattern);
    for (size_t i = 0; i < len; i++) out[i] = (uint8_t)(pattern[i % plen] ^ (i % 3));
}

static void make_file_payload(uint8_t* out, size_t len) {
    for (size_t i = 0; i < len; i++) out[i] = (uint8_t)(1 + i * 7);
}

static bool write_sample_container(const char* path) {
    VssnapMeta meta;
    fixture_meta(&meta);

    uint8_t timePayload[1024];
    uint8_t filePayload[37];
    make_time_payload(timePayload, sizeof(timePayload));
    make_file_payload(filePayload, sizeof(filePayload));

    VssnapWriter* writer = vssnap_writer_create(path, &meta);
    if (!writer) {
        fprintf(stderr, "writer create failed: %s\n", vssnap_last_diagnostic());
        return false;
    }
    VssnapError err = vssnap_writer_add_chunk(writer, "TIME", 1, timePayload, sizeof(timePayload));
    if (err != VSSNAP_OK) {
        fprintf(stderr, "add TIME failed: %s\n", vssnap_error_name(err));
        vssnap_writer_free(writer);
        return false;
    }
    err = vssnap_writer_add_chunk(writer, "FILE", 1, filePayload, sizeof(filePayload));
    if (err != VSSNAP_OK) {
        fprintf(stderr, "add FILE failed: %s\n", vssnap_error_name(err));
        vssnap_writer_free(writer);
        return false;
    }
    err = vssnap_writer_commit(writer);
    vssnap_writer_free(writer);
    if (err != VSSNAP_OK) {
        fprintf(stderr, "commit failed: %s\n", vssnap_error_name(err));
        return false;
    }
    return true;
}

typedef struct {
    uint8_t* bytes;
    size_t len;
    uint32_t headerLen;
    uint32_t chunkCount;
    size_t jsonOffset;
    size_t countOffset;
    size_t dirOffset;
} Image;

static bool load_image(const char* path, Image* image) {
    memset(image, 0, sizeof(*image));
    image->bytes = read_file(path, &image->len);
    if (!image->bytes || image->len < 16) return false;
    image->headerLen = read_u32le_at(image->bytes + 8);
    image->jsonOffset = 12;
    image->countOffset = image->jsonOffset + image->headerLen;
    image->chunkCount = read_u32le_at(image->bytes + image->countOffset);
    image->dirOffset = image->countOffset + 4;
    return true;
}

static void free_image(Image* image) {
    free(image->bytes);
    memset(image, 0, sizeof(*image));
}

static size_t entry_offset(const Image* image, uint32_t index) {
    return image->dirOffset + (size_t)index * VSSNAP_DIRECTORY_ENTRY_SIZE;
}

static void mutate_write(const char* sourcePath, const char* outPath, void (*mutate)(Image*, void*), void* user) {
    Image image;
    if (!load_image(sourcePath, &image)) {
        fprintf(stderr, "FAIL: could not load sample image for mutation\n");
        failures++;
        return;
    }
    mutate(&image, user);
    if (!write_file(outPath, image.bytes, image.len)) {
        fprintf(stderr, "FAIL: could not write mutated image\n");
        failures++;
    }
    free_image(&image);
}

static void expect_open_error(const char* path, VssnapError expected, const char* caseName) {
    VssnapReader* reader = vssnap_reader_open(path);
    if (reader) {
        fprintf(stderr, "FAIL negative case %s: reader unexpectedly opened\n", caseName);
        vssnap_reader_close(reader);
        failures++;
        return;
    }
    VssnapError actual = vssnap_last_error();
    if (actual != expected) {
        fprintf(stderr, "FAIL negative case %s: got %s, expected %s (%s)\n", caseName,
                vssnap_error_name(actual), vssnap_error_name(expected), vssnap_last_diagnostic());
        failures++;
    }
}

static const uint8_t* find_in_json_header(const Image* im, const char* needle) {
    size_t needleLen = strlen(needle);
    if (needleLen == 0 || needleLen > im->headerLen) return NULL;
    const uint8_t* start = im->bytes + im->jsonOffset;
    for (size_t i = 0; i + needleLen <= im->headerLen; i++) {
        if (memcmp(start + i, needle, needleLen) == 0) return start + i;
    }
    return NULL;
}

static void note_missing_json_needle(const char* caseName) {
    fprintf(stderr, "FAIL: could not find JSON mutation needle for %s\n", caseName);
    failures++;
}

static void mut_bad_magic(Image* im, void* user) { (void)user; im->bytes[0] = 'X'; }
static void mut_invalid_utf8(Image* im, void* user) { (void)user; im->bytes[im->jsonOffset] = 0xFF; }
static void mut_non_object_json(Image* im, void* user) {
    (void)user;
    im->bytes[im->jsonOffset] = '[';
    for (uint32_t i = 1; i + 1 < im->headerLen; i++) im->bytes[im->jsonOffset + i] = ' ';
    im->bytes[im->jsonOffset + im->headerLen - 1] = ']';
}
static void mut_truncated_json(Image* im, void* user) {
    (void)user;
    im->bytes[im->jsonOffset + im->headerLen - 1] = ' ';
}
static void mut_chunk_count_zero(Image* im, void* user) {
    (void)user;
    write_u32le_at(im->bytes + im->countOffset, 0);
}
static void mut_unknown_chunk(Image* im, void* user) {
    (void)user;
    memcpy(im->bytes + entry_offset(im, 1), "ZZZZ", 4);
}
static void mut_unknown_version(Image* im, void* user) {
    (void)user;
    write_u32le_at(im->bytes + entry_offset(im, 1) + 4, 2);
}
static void mut_duplicate_chunk(Image* im, void* user) {
    (void)user;
    memcpy(im->bytes + entry_offset(im, 1), "META", 4);
}
static void mut_missing_meta(Image* im, void* user) {
    (void)user;
    memcpy(im->bytes + entry_offset(im, 0), "GRPH", 4);
}
static void mut_unknown_flags(Image* im, void* user) {
    (void)user;
    write_u32le_at(im->bytes + entry_offset(im, 1) + 8, 2);
}
static void mut_bad_chunk_sha(Image* im, void* user) {
    (void)user;
    im->bytes[entry_offset(im, 1) + 28] ^= 0x01;
}
static void mut_overlap(Image* im, void* user) {
    (void)user;
    size_t e0 = entry_offset(im, 0);
    uint64_t firstOffset = read_u64le_at(im->bytes + e0 + 60);
    write_u64le_at(im->bytes + entry_offset(im, 1) + 60, firstOffset + 1);
}
static void mut_out_of_order(Image* im, void* user) {
    (void)user;
    size_t e1 = entry_offset(im, 1);
    size_t e2 = entry_offset(im, 2);
    uint64_t o1 = read_u64le_at(im->bytes + e1 + 60);
    uint64_t o2 = read_u64le_at(im->bytes + e2 + 60);
    write_u64le_at(im->bytes + e1 + 60, o2);
    write_u64le_at(im->bytes + e2 + 60, o1);
}
static void mut_gap(Image* im, void* user) {
    (void)user;
    size_t e1 = entry_offset(im, 1);
    uint64_t off = read_u64le_at(im->bytes + e1 + 60);
    write_u64le_at(im->bytes + e1 + 60, off + 1);
}
static void mut_overflow(Image* im, void* user) {
    (void)user;
    size_t e1 = entry_offset(im, 1);
    uint64_t off = read_u64le_at(im->bytes + e1 + 60);
    write_u64le_at(im->bytes + e1 + 20, UINT64_MAX - off + 1);
}
static void mut_uncompressed_size_mismatch(Image* im, void* user) {
    (void)user;
    size_t e2 = entry_offset(im, 2);
    uint64_t compressed = read_u64le_at(im->bytes + e2 + 20);
    write_u64le_at(im->bytes + e2 + 20, compressed + 1);
}
static void mut_bomb_cap(Image* im, void* user) {
    (void)user;
    write_u64le_at(im->bytes + entry_offset(im, 1) + 12, VSSNAP_MAX_CHUNK_UNCOMPRESSED_BYTES + 1);
}
static void mut_inflate_size_mismatch(Image* im, void* user) {
    (void)user;
    size_t e1 = entry_offset(im, 1);
    uint64_t uncompressed = read_u64le_at(im->bytes + e1 + 12);
    write_u64le_at(im->bytes + e1 + 12, uncompressed + 1);
}
static void mut_inflate_size_smaller(Image* im, void* user) {
    (void)user;
    size_t e1 = entry_offset(im, 1);
    uint64_t uncompressed = read_u64le_at(im->bytes + e1 + 12);
    write_u64le_at(im->bytes + e1 + 12, uncompressed - 1);
}
static void update_uncompressed_meta_sha(Image* im, uint64_t metaOffset) {
    uint8_t digest[32];
    sha256(im->bytes + metaOffset, VSSNAP_META_WIRE_SIZE, digest);
    memcpy(im->bytes + entry_offset(im, 0) + 28, digest, 32);
}

static void mut_meta_real_width(Image* im, void* user) {
    (void)user;
    uint64_t metaOffset = read_u64le_at(im->bytes + entry_offset(im, 0) + 60);
    write_u32le_at(im->bytes + metaOffset + 8, 9);
    update_uncompressed_meta_sha(im, metaOffset);
}
static void mut_meta_schema_major(Image* im, void* user) {
    (void)user;
    uint64_t metaOffset = read_u64le_at(im->bytes + entry_offset(im, 0) + 60);
    write_u32le_at(im->bytes + metaOffset, VSSNAP_SCHEMA_MAJOR + 1);
    update_uncompressed_meta_sha(im, metaOffset);
}
static void mutate_json_scalar_digit(Image* im, const char* key, char digit, const char* caseName) {
    const uint8_t* pos = find_in_json_header(im, key);
    if (!pos) {
        note_missing_json_needle(caseName);
        return;
    }
    size_t valueOffset = (size_t)(pos - im->bytes) + strlen(key);
    im->bytes[valueOffset] = (uint8_t)digit;
}

static void mut_json_real_width(Image* im, void* user) {
    (void)user;
    mutate_json_scalar_digit(im, "\"real_width\":", '9', "JSON real_width");
}

static void mut_json_schema_major(Image* im, void* user) {
    (void)user;
    mutate_json_scalar_digit(im, "\"schema_major\":", '2', "JSON schema_major");
}

static void mut_json_schema_minor(Image* im, void* user) {
    (void)user;
    mutate_json_scalar_digit(im, "\"schema_minor\":", '1', "JSON schema_minor");
}

static void mut_json_meta_visibility(Image* im, void* user) {
    (void)user;
    static const char key[] = "\"meta_visibility\":";
    const uint8_t* pos = find_in_json_header(im, "\"meta_visibility\":\"invisible\"");
    if (!pos) {
        note_missing_json_needle("JSON meta_visibility");
        return;
    }
    size_t valueOffset = (size_t)(pos - im->bytes) + strlen(key) + 1;
    memcpy(im->bytes + valueOffset, "bogusmode", strlen("bogusmode"));
}
static void mut_truncated_deflate(Image* im, void* user) {
    (void)user;
    size_t e1 = entry_offset(im, 1);
    size_t e2 = entry_offset(im, 2);
    uint64_t payloadOffset = read_u64le_at(im->bytes + e1 + 60);
    uint64_t compressedSize = read_u64le_at(im->bytes + e1 + 20);
    uint64_t filePayloadOffset = read_u64le_at(im->bytes + e2 + 60);
    if (compressedSize > 1) {
        /* Physically remove the final compressed byte and shift the following
         * FILE payload left. Directory offsets/sizes are then updated so the
         * container remains contiguous: the inflater genuinely sees a prefix. */
        size_t removedAt = (size_t)(payloadOffset + compressedSize - 1);
        memmove(im->bytes + removedAt, im->bytes + removedAt + 1, im->len - removedAt - 1);
        im->len--;
        write_u64le_at(im->bytes + e1 + 20, compressedSize - 1);
        write_u64le_at(im->bytes + e2 + 60, filePayloadOffset - 1);
    }
}

static void test_sha256_vectors(void) {
    static const char* abc = "abc";
    static const char* abcExpected = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    uint8_t out[32];
    char hex[65];

    sha256(abc, strlen(abc), out);
    hex_encode(out, 32, hex);
    CHECK_TRUE(strcmp(hex, abcExpected) == 0, "sha256 one-shot abc vector");

    Sha256 ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, "a", 1);
    sha256_update(&ctx, "bc", 2);
    sha256_final(&ctx, out);
    hex_encode(out, 32, hex);
    CHECK_TRUE(strcmp(hex, abcExpected) == 0, "sha256 streaming split vector");

    sha256(NULL, 0, out);
    hex_encode(out, 32, hex);
    CHECK_TRUE(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0,
               "sha256 empty vector");

    static const char* longVector = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256_init(&ctx);
    size_t longLen = strlen(longVector);
    sha256_update(&ctx, longVector, 13);
    sha256_update(&ctx, longVector + 13, longLen - 13);
    sha256_final(&ctx, out);
    hex_encode(out, 32, hex);
    CHECK_TRUE(strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1") == 0,
               "sha256 multi-block vector");
}

static void test_roundtrip_and_determinism(const char* pathA, const char* pathB) {
    CHECK_TRUE(write_sample_container(pathA), "write sample A");
    CHECK_TRUE(write_sample_container(pathB), "write sample B");

    size_t lenA = 0, lenB = 0;
    uint8_t* bytesA = read_file(pathA, &lenA);
    uint8_t* bytesB = read_file(pathB, &lenB);
    CHECK_TRUE(bytesA != NULL && bytesB != NULL, "read deterministic outputs");
    if (bytesA && bytesB) {
        CHECK_TRUE(lenA == lenB && memcmp(bytesA, bytesB, lenA) == 0, "writer output is deterministic byte-for-byte");
    }
    free(bytesA);
    free(bytesB);

    VssnapReader* reader = vssnap_reader_open(pathA);
    if (!reader) {
        fprintf(stderr, "FAIL: valid sample did not open: %s %s\n",
                vssnap_error_name(vssnap_last_error()), vssnap_last_diagnostic());
        failures++;
        return;
    }

    const VssnapMeta* meta = vssnap_reader_meta(reader);
    CHECK_TRUE(meta != NULL, "reader exposes META");
    if (meta) {
        CHECK_EQ_U32(meta->schemaMajor, VSSNAP_SCHEMA_MAJOR, "schema major round-trip");
        CHECK_EQ_U32(meta->schemaMinor, VSSNAP_SCHEMA_MINOR, "schema minor round-trip");
        CHECK_EQ_U32(meta->realWidth, 8, "real width round-trip");
        CHECK_EQ_U64(meta->captureFrame, 996, "capture frame round-trip");
        CHECK_TRUE(strcmp(meta->engineCommit, "fixture-engine-commit") == 0, "engine commit round-trip");
        CHECK_TRUE(strcmp(meta->captureLane, "fixture-lane") == 0, "capture lane round-trip");
        CHECK_TRUE(strcmp(meta->metaVisibility, "invisible") == 0, "meta visibility round-trip");
    }
    CHECK_EQ_U32(vssnap_reader_chunk_count(reader), 3, "sample has META + TIME + FILE");

    uint8_t expectedTime[1024];
    uint8_t expectedFile[37];
    make_time_payload(expectedTime, sizeof(expectedTime));
    make_file_payload(expectedFile, sizeof(expectedFile));

    uint8_t* bytes = NULL;
    size_t len = 0;
    uint32_t version = 0;
    VssnapError err = vssnap_reader_chunk(reader, "TIME", &bytes, &len, &version);
    CHECK_TRUE(err == VSSNAP_OK, "TIME chunk read");
    CHECK_EQ_U32(version, 1, "TIME version");
    CHECK_EQ_U64(len, sizeof(expectedTime), "TIME length");
    if (bytes) CHECK_TRUE(memcmp(bytes, expectedTime, sizeof(expectedTime)) == 0, "TIME bytes round-trip");
    free(bytes);
    bytes = NULL;

    err = vssnap_reader_chunk(reader, "FILE", &bytes, &len, &version);
    CHECK_TRUE(err == VSSNAP_OK, "FILE chunk read");
    CHECK_EQ_U32(version, 1, "FILE version");
    CHECK_EQ_U64(len, sizeof(expectedFile), "FILE length");
    if (bytes) CHECK_TRUE(memcmp(bytes, expectedFile, sizeof(expectedFile)) == 0, "FILE bytes round-trip");
    free(bytes);
    bytes = NULL;

    VssnapChunkInfo timeInfo;
    CHECK_TRUE(vssnap_reader_chunk_info(reader, "TIME", &timeInfo), "TIME directory info");
    CHECK_TRUE((timeInfo.flags & VSSNAP_CHUNK_FLAG_DEFLATE) != 0, "TIME is deflate-compressed");
    uint8_t expectedHash[32];
    sha256(expectedTime, sizeof(expectedTime), expectedHash);
    CHECK_TRUE(memcmp(timeInfo.sha256, expectedHash, 32) == 0, "directory SHA-256 is over uncompressed TIME payload");

    VssnapChunkInfo fileInfo;
    CHECK_TRUE(vssnap_reader_chunk_info(reader, "FILE", &fileInfo), "FILE directory info");
    CHECK_TRUE((fileInfo.flags & VSSNAP_CHUNK_FLAG_DEFLATE) == 0, "FILE is uncompressed");

    VssnapMeta wrongMeta;
    fixture_meta(&wrongMeta);
    wrongMeta.donorSha256[0] ^= 0x01;
    err = vssnap_reader_validate_donor(reader, wrongMeta.donorSha256);
    CHECK_TRUE(err == VSSNAP_ERROR_WRONG_DONOR_HASH, "wrong donor hash returns named error");

    err = vssnap_reader_validate_donor(reader, meta->donorSha256);
    CHECK_TRUE(err == VSSNAP_OK, "correct donor hash validates");

    vssnap_reader_close(reader);
}
static void test_writer_rejects_invalid_meta_visibility(const char* path) {
    VssnapMeta meta;
    fixture_meta(&meta);
    strcpy(meta.metaVisibility, "bogusmode");

    VssnapWriter* writer = vssnap_writer_create(path, &meta);
    CHECK_TRUE(writer == NULL, "writer rejects invalid meta_visibility");
    if (writer) {
        vssnap_writer_free(writer);
        return;
    }
    VssnapError actual = vssnap_last_error();
    if (actual != VSSNAP_ERROR_INVALID_META_VISIBILITY) {
        fprintf(stderr, "FAIL writer invalid meta_visibility: got %s, expected %s (%s)\n",
                vssnap_error_name(actual), vssnap_error_name(VSSNAP_ERROR_INVALID_META_VISIBILITY), vssnap_last_diagnostic());
        failures++;
    }
    CHECK_TRUE(strstr(vssnap_last_diagnostic(), "invisible") != NULL,
               "writer invalid meta_visibility diagnostic names the required mode");
    remove(path);
}

static void test_negative_cases(const char* samplePath, const char* mutatedPath) {
    struct Case {
        const char* name;
        void (*mutate)(Image*, void*);
        VssnapError expected;
    } cases[] = {
        {"bad magic", mut_bad_magic, VSSNAP_ERROR_BAD_MAGIC},
        {"invalid UTF-8 JSON header", mut_invalid_utf8, VSSNAP_ERROR_INVALID_UTF8_HEADER},
        {"non-object JSON header", mut_non_object_json, VSSNAP_ERROR_JSON_HEADER_NOT_OBJECT},
        {"truncated/malformed JSON header", mut_truncated_json, VSSNAP_ERROR_INVALID_JSON_HEADER},
        {"chunk_count zero", mut_chunk_count_zero, VSSNAP_ERROR_CHUNK_COUNT_ZERO},
        {"unknown chunk fourcc", mut_unknown_chunk, VSSNAP_ERROR_UNKNOWN_CHUNK},
        {"unknown chunk version", mut_unknown_version, VSSNAP_ERROR_UNKNOWN_CHUNK_VERSION},
        {"duplicate chunk", mut_duplicate_chunk, VSSNAP_ERROR_DUPLICATE_CHUNK},
        {"missing required META", mut_missing_meta, VSSNAP_ERROR_MISSING_META},
        {"unknown flags bits", mut_unknown_flags, VSSNAP_ERROR_UNKNOWN_FLAGS},
        {"bad chunk sha256", mut_bad_chunk_sha, VSSNAP_ERROR_BAD_CHUNK_SHA256},
        {"overlapping offsets", mut_overlap, VSSNAP_ERROR_DIRECTORY_OVERLAP},
        {"out-of-order offsets", mut_out_of_order, VSSNAP_ERROR_DIRECTORY_OUT_OF_ORDER},
        {"directory gap", mut_gap, VSSNAP_ERROR_DIRECTORY_GAP},
        {"overflowing directory extent", mut_overflow, VSSNAP_ERROR_DIRECTORY_OVERFLOW},
        {"uncompressed size mismatch", mut_uncompressed_size_mismatch, VSSNAP_ERROR_SIZE_MISMATCH_UNCOMPRESSED},
        {"deflate bomb cap", mut_bomb_cap, VSSNAP_ERROR_CHUNK_TOO_LARGE},
        {"decompressed byte count mismatch", mut_inflate_size_mismatch, VSSNAP_ERROR_DEFLATE_SIZE_MISMATCH},
        {"decompressed byte count smaller than stream", mut_inflate_size_smaller, VSSNAP_ERROR_DEFLATE_SIZE_MISMATCH},
        {"binary META real_width != 8", mut_meta_real_width, VSSNAP_ERROR_REAL_WIDTH_UNSUPPORTED},
        {"binary META incompatible semantic major", mut_meta_schema_major, VSSNAP_ERROR_INCOMPATIBLE_SCHEMA},
        {"JSON-only real_width 9", mut_json_real_width, VSSNAP_ERROR_REAL_WIDTH_UNSUPPORTED},
        {"JSON-only schema_major 2", mut_json_schema_major, VSSNAP_ERROR_INCOMPATIBLE_SCHEMA},
        {"JSON-only schema_minor 1", mut_json_schema_minor, VSSNAP_ERROR_INCOMPATIBLE_SCHEMA},
        {"JSON-only invalid meta_visibility", mut_json_meta_visibility, VSSNAP_ERROR_INVALID_META_VISIBILITY},
        {"truncated deflate stream", mut_truncated_deflate, VSSNAP_ERROR_DEFLATE_TRUNCATED},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        mutate_write(samplePath, mutatedPath, cases[i].mutate, NULL);
        expect_open_error(mutatedPath, cases[i].expected, cases[i].name);
    }

    size_t len = 0;
    uint8_t* bytes = read_file(samplePath, &len);
    CHECK_TRUE(bytes != NULL, "read sample for trailing/truncated cases");
    if (bytes) {
        uint8_t* trailing = (uint8_t*)malloc(len + 1);
        if (trailing) {
            memcpy(trailing, bytes, len);
            trailing[len] = 0x5A;
            CHECK_TRUE(write_file(mutatedPath, trailing, len + 1), "write trailing garbage case");
            expect_open_error(mutatedPath, VSSNAP_ERROR_TRAILING_GARBAGE, "trailing garbage");
            free(trailing);
        } else {
            failures++;
        }
        CHECK_TRUE(write_file(mutatedPath, bytes, len - 1), "write truncated file case");
        expect_open_error(mutatedPath, VSSNAP_ERROR_TRUNCATED_FILE, "truncated file");
        free(bytes);
    }
}

int main(int argc, char** argv) {
    if (argc == 3 && strcmp(argv[1], "--write-fixture") == 0) {
        if (!write_sample_container(argv[2])) {
            fprintf(stderr, "failed to write fixture: %s\n", argv[2]);
            return 1;
        }
        return 0;
    }

    const char* sampleA = "test_vssnap_sample_a.vssnap";
    const char* sampleB = "test_vssnap_sample_b.vssnap";
    const char* mutated = "test_vssnap_mutated.vssnap";
    const char* writerInvalid = "test_vssnap_writer_invalid.vssnap";
    remove(sampleA);
    remove(sampleB);
    remove(mutated);
    remove(writerInvalid);

    test_sha256_vectors();
    test_roundtrip_and_determinism(sampleA, sampleB);
    test_writer_rejects_invalid_meta_visibility(writerInvalid);
    test_negative_cases(sampleA, mutated);

    remove(sampleA);
    remove(sampleB);
    remove(mutated);
    remove(writerInvalid);

    if (failures != 0) {
        fprintf(stderr, "test_vssnap_container: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_vssnap_container: PASS\n");
    return 0;
}
